// SPDX-License-Identifier: GPL-2.0-or-later
#include "local_rpc_service.hpp"
#include "biglybtc/queue_observations.hpp"
#include "biglybtc/saved_dnd.hpp"

#include "application_settings.hpp"
#include "network_policy.hpp"
#include <biglybtc/queue_policy.hpp>

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QSet>
#include <QVariant>
#include <libtorrent/peer_info.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <ranges>

namespace biglybtc::app {
namespace {
namespace rpc = plugins::rpc;
constexpr char startStopped[] = "Default Start Torrents Stopped";

std::unexpected<rpc::Failure> permission() {
  return std::unexpected(rpc::Failure{rpc::Failure::Kind::Permission, {}, {}});
}

std::unexpected<rpc::Failure> failure(QString message) {
  return std::unexpected(rpc::Failure{rpc::Failure::Kind::Textual, std::move(message), {}});
}

constexpr std::array metadataNames{
    std::pair{u"comment", u"comment"}, std::pair{u"creator", u"creator"}, std::pair{u"dateCreated", u"date_created"},
    std::pair{u"file-count", u"file_count"}, std::pair{u"isPrivate", u"is_private"},
    std::pair{u"pieceCount", u"piece_count"}, std::pair{u"pieceSize", u"piece_size"},
    std::pair{u"metadataPercentComplete", u"metadata_percent_complete"}};

constexpr std::array transferNames{
    std::pair{u"downloadedEver", u"downloaded_ever"}, std::pair{u"uploadedEver", u"uploaded_ever"},
    std::pair{u"rateDownload", u"rate_download"}, std::pair{u"rateUpload", u"rate_upload"}};

constexpr std::array rateLimitNames{
    std::pair{u"downloadLimit", u"download_limit"}, std::pair{u"downloadLimited", u"download_limited"},
    std::pair{u"uploadLimit", u"upload_limit"}, std::pair{u"uploadLimited", u"upload_limited"}};

const char16_t* fieldName(const std::pair<const char16_t*, const char16_t*>& names, bool jsonrpc2) {
  return jsonrpc2 ? names.second : names.first;
}

constexpr std::array peerCountNames{
    std::pair{u"peersConnected", u"peers_connected"},
    std::pair{u"leechers", u"leechers"},
    std::pair{u"seeders", u"seeders"},
};
constexpr std::array peerActivityNames{
    std::pair{u"peersGettingFromUs", u"peers_getting_from_us"},
    std::pair{u"peersSendingToUs", u"peers_sending_to_us"},
    std::pair{u"webseedsSendingToUs", u"webseeds_sending_to_us"},
};

constexpr std::array peerDetailNames{
    std::pair{u"address", u"address"}, std::pair{u"clientName", u"client_name"}, std::pair{u"cc", u"cc"},
    std::pair{u"clientIsChoked", u"client_is_choked"}, std::pair{u"clientIsInterested", u"client_is_interested"},
    std::pair{u"flagStr", u"flag_str"}, std::pair{u"isDownloadingFrom", u"is_downloading_from"},
    std::pair{u"isEncrypted", u"is_encrypted"}, std::pair{u"isIncoming", u"is_incoming"},
    std::pair{u"isUploadingTo", u"is_uploading_to"}, std::pair{u"isUTP", u"is_u_t_p"},
    std::pair{u"peerIsChoked", u"peer_is_choked"}, std::pair{u"peerIsInterested", u"peer_is_interested"},
    std::pair{u"port", u"port"}, std::pair{u"progress", u"progress"},
    std::pair{u"rateToClient", u"rate_to_client"}, std::pair{u"rateToPeer", u"rate_to_peer"},
    std::pair{u"source", u"source"}, std::pair{u"state", u"state"}};

std::optional<QSet<QString>> peerDetailFields(const rpc::Call& call) {
  const auto value = call.arguments.value(QStringLiteral("peer-fields"));
  QSet<QString> selected;
  if (value.isUndefined() || value.isNull() || (value.isArray() && value.toArray().isEmpty())) {
    for (const auto& names : peerDetailNames) { selected.insert(QString::fromUtf16(names.first)); }
    return selected;
  }
  if (!value.isArray() || value.toArray().size() > 32) { return std::nullopt; }
  for (const auto& field : value.toArray()) {
    if (!field.isString()) { return std::nullopt; }
    const auto name = field.toString();
    for (const auto& names : peerDetailNames) {
      if (name == names.first) {
        selected.insert(QString::fromUtf16(names.first));
        break;
      }
    }
  }
  return selected;
}

QJsonObject peerDetailRow(const LocalRpcService::PeerConnection& connection, const QSet<QString>& fields, bool rpc2) {
  using libtorrent::peer_info;
  const auto& peer = connection.peer;
  QString source;
  if (peer.incoming) { source = QStringLiteral("Incoming"); }
  else if (peer.holePunched) { source = QStringLiteral("HolePunch"); }
  else if (peer.webSeed) { source = QStringLiteral("Plugin"); }
  else if (peer.sources == static_cast<unsigned char>(peer_info::incoming)) { source = QStringLiteral("Incoming"); }
  else if (peer.sources == static_cast<unsigned char>(peer_info::tracker)) { source = QStringLiteral("Tracker"); }
  else if (peer.sources == static_cast<unsigned char>(peer_info::dht)) { source = QStringLiteral("DHT"); }
  else if (peer.sources == static_cast<unsigned char>(peer_info::pex)) { source = QStringLiteral("PeerExchange"); }
  const bool canDownload = peer.state == 3 && !peer.remoteChoked && peer.interesting;
  const bool downloading = canDownload && peer.downRate > 0;
  const bool uploading = peer.upRate > 0;
  // xmwebui sees an empty transport description before the connection opens.
  const bool encrypted = peer.state == 1 || peer.encrypted;
  const bool utp = peer.state != 1 && peer.utp;
  QString flags;
  if (peer.optimistic) { flags += u'O'; }
  if (canDownload) { flags += downloading ? u'D' : u'd'; }
  if (uploading) { flags += u'U'; }
  else if (!peer.choked && peer.remoteInterested) { flags += u'u'; }
  if (!peer.remoteChoked && !peer.interesting) { flags += u'K'; }
  if (!peer.choked && !peer.remoteInterested) { flags += u'?'; }
  if (encrypted) { flags += u'E'; }
  if (source == u"DHT") { flags += u'H'; }
  else if (source == u"PeerExchange") { flags += u'X'; }
  else if (source == u"Incoming") { flags += u'I'; }
  if (utp) { flags += u'T'; }
  const std::array<QJsonValue, peerDetailNames.size()> values{
      QString::fromStdString(peer.address), QString::fromUtf8(peer.client.data(),
          static_cast<qsizetype>(std::min<std::size_t>(peer.client.size(), 1024))), connection.countryCode,
      peer.choked, peer.remoteInterested, flags, downloading, encrypted, peer.incoming, uploading, utp,
      peer.remoteChoked, peer.interesting, int(peer.port), (std::max(0, peer.progressPpm) / 1000) / 1000.0,
      peer.downRate, peer.upRate, source, peer.state * 10};
  QJsonObject row;
  for (std::size_t i = 0; i < peerDetailNames.size(); ++i) {
    const auto& names = peerDetailNames[i];
    if (fields.contains(QString::fromUtf16(names.first))) { row.insert(QString::fromUtf16(fieldName(names, rpc2)), values[i]); }
  }
  return row;
}

struct Fields {
  bool id = false;
  bool name = false;
  bool hash = false;
  bool size = false;
  bool status = false;
  bool trackers = false;
  bool peers = false;
  bool error = false;
  bool errorString = false;
  bool force = false;
  bool position = false;
  bool added = false;
  bool directory = false;
  bool selectedSize = false;
  bool selectedRemaining = false;
  bool selectedPercent = false;
  bool files = false;
  bool fileStats = false;
  bool haveValid = false;
  bool desiredAvailable = false;
  bool haveUnchecked = false;
  bool finished = false;
  bool corrupt = false;
  bool started = false;
  bool activity = false;
  bool activityRelative = false;
  bool uploadRatio = false;
  bool eta = false;
  bool stalled = false;
  bool recheckProgress = false;
  bool seedRatioLimit = false;
  bool seedRatioMode = false;
  QSet<QString> metadata;
  QSet<QString> transfers;
  QSet<QString> rateLimits;
  QSet<QString> peerCounts;
  QSet<QString> peerActivity;
};

std::optional<Fields> fields(const rpc::Call& call) {
  const auto value = call.arguments.value(QStringLiteral("fields"));
  if (!value.isArray() || value.toArray().isEmpty() || value.toArray().size() > 32) { return std::nullopt; }
  Fields selection;
  for (const auto& field : value.toArray()) {
    const auto name = field.toString();
    if (name == u"id") { selection.id = true; }
    else if (name == u"name") { selection.name = true; }
    else if (name == (call.jsonrpc2 ? u"hash_string" : u"hashString")) { selection.hash = true; }
    else if (name == (call.jsonrpc2 ? u"total_size" : u"totalSize")) { selection.size = true; }
    else if (name == u"status") { selection.status = true; }
    else if (name == u"trackers") { selection.trackers = true; }
    else if (name == u"peers") { selection.peers = true; }
    else if (name == (call.jsonrpc2 ? u"desired_available" : u"desiredAvailable")) { selection.desiredAvailable = true; }
    else if (name == u"files") { selection.files = true; }
    else if (name == u"error") { selection.error = true; }
    else if (name == (call.jsonrpc2 ? u"error_string" : u"errorString")) { selection.errorString = true; }
    else if (name == (call.jsonrpc2 ? u"is_forced" : u"isForced")) { selection.force = true; }
    else if (name == (call.jsonrpc2 ? u"queue_position" : u"queuePosition")) { selection.position = true; }
    else if (name == (call.jsonrpc2 ? u"added_date" : u"addedDate")) { selection.added = true; }
    else if (name == (call.jsonrpc2 ? u"download_dir" : u"downloadDir")) { selection.directory = true; }
    else if (name == (call.jsonrpc2 ? u"size_when_done" : u"sizeWhenDone")) { selection.selectedSize = true; }
    else if (name == (call.jsonrpc2 ? u"left_until_done" : u"leftUntilDone")) { selection.selectedRemaining = true; }
    else if (name == (call.jsonrpc2 ? u"percent_done" : u"percentDone")) { selection.selectedPercent = true; }
    else if (name == (call.jsonrpc2 ? u"file_stats" : u"fileStats")) { selection.fileStats = true; }
    else if (name == (call.jsonrpc2 ? u"have_valid" : u"haveValid")) { selection.haveValid = true; }
    else if (name == (call.jsonrpc2 ? u"have_unchecked" : u"haveUnchecked")) { selection.haveUnchecked = true; }
    else if (name == (call.jsonrpc2 ? u"is_finished" : u"isFinished")) { selection.finished = true; }
    else if (name == (call.jsonrpc2 ? u"upload_ratio" : u"uploadRatio")) { selection.uploadRatio = true; }
    else if (name == (call.jsonrpc2 ? u"corrupt_ever" : u"corruptEver")) { selection.corrupt = true; }
    else if (name == (call.jsonrpc2 ? u"start_date" : u"startDate")) { selection.started = true; }
    else if (name == (call.jsonrpc2 ? u"activity_date" : u"activityDate")) { selection.activity = true; }
    else if (name == (call.jsonrpc2 ? u"activity_date_relative" : u"activityDateRelative")) { selection.activityRelative = true; }
    else if (name == u"eta") { selection.eta = true; }
    else if (name == (call.jsonrpc2 ? u"is_stalled" : u"isStalled")) { selection.stalled = true; }
    else if (name == (call.jsonrpc2 ? u"recheck_progress" : u"recheckProgress")) { selection.recheckProgress = true; }
    else if (name == (call.jsonrpc2 ? u"seed_ratio_limit" : u"seedRatioLimit")) { selection.seedRatioLimit = true; }
    else if (name == (call.jsonrpc2 ? u"seed_ratio_mode" : u"seedRatioMode")) { selection.seedRatioMode = true; }
    else if (std::ranges::any_of(metadataNames, [&](const auto& pair) {
      return name == fieldName(pair, call.jsonrpc2);
    })) { selection.metadata.insert(name); }
    else if (std::ranges::any_of(transferNames, [&](const auto& pair) {
      return name == fieldName(pair, call.jsonrpc2);
    })) { selection.transfers.insert(name); }
    else if (std::ranges::any_of(rateLimitNames, [&](const auto& pair) {
      return name == fieldName(pair, call.jsonrpc2);
    })) { selection.rateLimits.insert(name); }
    else if (std::ranges::any_of(peerCountNames, [&](const auto& pair) {
      return name == fieldName(pair, call.jsonrpc2);
    })) { selection.peerCounts.insert(name); }
    else if (std::ranges::any_of(peerActivityNames, [&](const auto& pair) {
      return name == fieldName(pair, call.jsonrpc2);
    })) { selection.peerActivity.insert(name); }
    else { return std::nullopt; }
  }
  return selection;
}

void addPeerCounts(QJsonObject& target, const QSet<QString>& fields, bool rpc2,
    qint64 leechers, qint64 seeds) {
  const std::array<qint64, peerCountNames.size()> counts{
      leechers + std::max<qint64>(0, seeds), leechers, seeds};
  for (std::size_t index = 0; index < counts.size(); ++index) {
    const auto key = QString::fromUtf16(fieldName(peerCountNames[index], rpc2));
    if (fields.contains(key)) { target.insert(key, counts[index]); }
  }
}

bool appendTracker(QJsonArray& rows, const QJsonValue& name, std::size_t& remainingBytes) {
  const auto size = name.toString().size();
  if (size > static_cast<qsizetype>(core::MaximumIntakeTrackerUrlBytes)) { return false; }
  QJsonObject row{{QStringLiteral("id"), static_cast<int>(rows.size()) + 1},
      {QStringLiteral("announce"), name}, {QStringLiteral("scrape"), name}, {QStringLiteral("tier"), 0}};
  const auto cost = static_cast<std::size_t>(QJsonDocument(row).toJson(QJsonDocument::Compact).size()) + 1;
  if (cost > remainingBytes) { return false; }
  remainingBytes -= cost;
  rows.append(std::move(row));
  return true;
}

std::optional<QJsonArray> trackerRows(const core::TorrentIntakeTrackerFields& fields,
    const std::map<std::string, std::int64_t, std::less<>>& terminals,
    bool completeSets, bool helperActive, std::size_t& remainingBytes) {
  QJsonArray rows;
  const auto primary = QString::fromStdString(fields.announce);
  bool primaryInList = false;
  const auto append = [&](const QString& name) {
    return name.isEmpty() || name.startsWith(u"dht:", Qt::CaseInsensitive) || appendTracker(rows, name, remainingBytes);
  };
  const auto display = [&](const auto& group) {
    auto newest = std::int64_t{0};
    auto name = group.front();
    for (const auto& url : group) {
      const auto result = terminals.find(engine::existingTrackerRuntimeUrl(url));
      if (result != terminals.end() && result->second > newest) {
        newest = result->second;
        name = url;
      }
    }
    if (helperActive) { name = name.substr(0, name.find('?')); }
    return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
  };
  for (const auto& group : fields.tiers) {
    if (group.empty()) { continue; }
    primaryInList |= std::ranges::any_of(group, [&](const auto& url) {
      return primary.compare(QString::fromStdString(url), Qt::CaseInsensitive) == 0;
    });
    if (!QString::fromStdString(group.front()).startsWith(u"dht:", Qt::CaseInsensitive) &&
        !append(display(group))) { return {}; }
  }
  if ((!completeSets || fields.tiers.empty()) && !primaryInList && !append(display(std::array{fields.announce}))) { return {}; }
  return rows;
}

void addPeerActivity(QJsonObject& target, const QSet<QString>& fields, bool rpc2,
    const engine::PeerTransferActivity& activity) {
  const std::array counts{activity.downloadingFromUs, activity.uploadingToUs, activity.webSeeds};
  for (std::size_t index = 0; index < counts.size(); ++index) {
    const auto key = QString::fromUtf16(fieldName(peerActivityNames[index], rpc2));
    if (fields.contains(key)) { target.insert(key, static_cast<qint64>(counts[index])); }
  }
}

struct FileStatsFields {
  bool downloaded = true;
  bool wanted = true;
  bool priority = true;
};

QJsonValue fileFieldSelection(const rpc::Call& call) {
  auto value = call.arguments.value(QStringLiteral("file-fields"));
  if (call.jsonrpc2 && value.isUndefined()) { value = call.arguments.value(QStringLiteral("file_fields")); }
  return value;
}

std::optional<FileStatsFields> fileStatsFields(const rpc::Call& call) {
  const auto value = fileFieldSelection(call);
  if (value.isUndefined() || value.isNull()) { return FileStatsFields{}; }
  if (!value.isArray() || value.toArray().size() > 32) { return std::nullopt; }
  const auto names = value.toArray();
  if (names.isEmpty()) { return FileStatsFields{}; }
  FileStatsFields selected{false, false, false};
  for (const auto& field : names) {
    if (!field.isString()) { return std::nullopt; }
    const auto name = field.toString();
    if (name == u"bytesCompleted" || (call.jsonrpc2 && name == u"bytes_completed")) { selected.downloaded = true; }
    else if (name == u"wanted") { selected.wanted = true; }
    else if (name == u"priority") { selected.priority = true; }
  }
  return selected;
}

QJsonObject fileStatsRow(const engine::TorrentFileStatistics& file, FileStatsFields fields, bool rpc2) {
  QJsonObject item;
  if (fields.downloaded) {
    item.insert(rpc2 ? QStringLiteral("bytes_completed") : QStringLiteral("bytesCompleted"),
        static_cast<qint64>(file.downloaded));
  }
  if (fields.wanted) { item.insert(QStringLiteral("wanted"), file.wanted); }
  if (fields.priority) {
    item.insert(QStringLiteral("priority"), file.priority < 0 ? -1 : file.priority > 0 ? 1 : 0);
  }
  return item;
}

struct FileListFields {
  FileStatsFields stats{true, false, false};
  bool name = true;
  bool length = true;
  bool index = false;
  bool legacyBytesCompleted = false;
  bool defaultFields = true;
};

std::optional<FileListFields> fileListFields(const rpc::Call& call) {
  const auto value = fileFieldSelection(call);
  if (value.isUndefined() || value.isNull()) { return FileListFields{}; }
  const auto statistics = fileStatsFields(call);
  if (!statistics) { return std::nullopt; }
  const auto names = value.toArray();
  if (names.isEmpty()) { return FileListFields{}; }
  return FileListFields{*statistics, names.contains(QStringLiteral("name")), names.contains(QStringLiteral("length")), true,
      call.jsonrpc2 && statistics->downloaded, false};
}

constexpr std::size_t MaximumFileRows = 10000;

struct FileListFilter {
  std::vector<qint64> indices;
  std::optional<QJsonArray> hashes;

  std::size_t size(std::size_t count) const { return indices.empty() ? count : indices.size(); }
  qint64 index(std::size_t offset) const {
    return indices.empty() ? static_cast<qint64>(offset) : indices[offset];
  }
  bool unchanged(std::size_t offset, const QJsonObject& row) const {
    return hashes && offset < static_cast<std::size_t>(hashes->size()) &&
        hashes->at(static_cast<qsizetype>(offset)) == row.value(QStringLiteral("hc"));
  }
};

std::optional<FileListFilter> fileListFilter(const rpc::Call& call, qint64 id,
    std::size_t& remainingIndices, std::size_t& remainingHashes) {
  const auto suffix = QString::number(id);
  const auto parameter = [&](QStringView legacy, QStringView rpc2) {
    auto value = call.arguments.value(legacy.toString() + suffix);
    if (call.jsonrpc2 && value.isUndefined()) { value = call.arguments.value(rpc2.toString() + suffix); }
    return value;
  };
  const auto fileIndex = [](const QJsonValue& value) {
    const auto number = value.toVariant();
    if (number.typeId() == QMetaType::LongLong || number.typeId() == QMetaType::Int) {
      return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(number.toLongLong()));
    }
    return static_cast<std::int32_t>(std::clamp(value.toDouble(),
        double(std::numeric_limits<std::int32_t>::min()), double(std::numeric_limits<std::int32_t>::max())));
  };
  FileListFilter result;
  const auto indices = parameter(u"file-indexes-", u"file_indexes_");
  if (indices.isDouble()) {
    if (remainingIndices == 0) { return {}; }
    --remainingIndices;
    result.indices.push_back(fileIndex(indices));
  } else if (indices.isArray()) {
    const auto list = indices.toArray();
    if (static_cast<std::size_t>(list.size()) > remainingIndices) { return {}; }
    remainingIndices -= static_cast<std::size_t>(list.size());
    result.indices.reserve(static_cast<std::size_t>(list.size()));
    for (const auto& index : list) {
      if (!index.isDouble()) { return {}; }
      result.indices.push_back(fileIndex(index));
    }
  } else if (!indices.isUndefined() && !indices.isNull()) {
    return {};
  }

  const auto hashes = parameter(u"files-hc-", u"files_hc_");
  if (hashes.isArray()) {
    const auto list = hashes.toArray();
    if (static_cast<std::size_t>(list.size()) > remainingHashes) { return {}; }
    remainingHashes -= static_cast<std::size_t>(list.size());
    result.hashes = list;
  } else if (hashes.isString()) {
    const auto csv = hashes.toString();
    result.hashes.emplace();
    qsizetype start = 0;
    while (start < csv.size()) {
      if (remainingHashes == 0) { return {}; }
      --remainingHashes;
      const auto comma = csv.indexOf(u',', start);
      const auto end = comma < 0 ? csv.size() : comma;
      result.hashes->append(csv.sliced(start, end - start));
      start = end + 1;
    }
  } else if (!hashes.isUndefined() && !hashes.isNull()) {
    return {};
  }
  return result;
}

std::optional<QMap<qint64, FileListFilter>> fileListFilters(const rpc::Call& call) {
  QMap<qint64, FileListFilter> filters;
  std::size_t remainingIndices = MaximumFileRows, remainingHashes = MaximumFileRows;
  for (auto it = call.arguments.constBegin(); it != call.arguments.constEnd(); ++it) {
    const QString key = it.key();
    for (const auto prefix : {u"file-indexes-", u"files-hc-", u"file_indexes_", u"files_hc_"}) {
      if (!key.startsWith(prefix) || (!call.jsonrpc2 && QStringView(prefix).endsWith(u'_'))) { continue; }
      bool valid = false;
      const auto id = QStringView(key).sliced(QStringView(prefix).size()).toLongLong(&valid);
      if (!valid || id <= 0 || filters.contains(id)) { break; }
      if (filters.size() >= 256) { return {}; }
      auto filter = fileListFilter(call, id, remainingIndices, remainingHashes);
      if (!filter) { return {}; }
      filters.insert(id, std::move(*filter));
      break;
    }
  }
  return filters;
}

std::int32_t javaStringHash(QStringView value) {
  std::uint32_t hash = 0;
  for (const QChar character : value) { hash = hash * 31 + character.unicode(); }
  return std::bit_cast<std::int32_t>(hash);
}

QString fileRowHash(const QJsonObject& row) {
  std::uint64_t hash = 0;
  for (const auto& key : row.keys()) {
    const auto field = row.value(key);
    hash = hash * 31 + static_cast<std::uint64_t>(javaStringHash(key));
    std::int32_t value = 0;
    if (field.isString()) { value = javaStringHash(field.toString()); }
    else if (field.isBool()) { value = field.toBool() ? 1231 : 1237; }
    else if (key == u"index") { value = field.toInt(); }
    else {
      const auto number = static_cast<std::uint64_t>(field.toInteger());
      value = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(number ^ (number >> 32)));
    }
    hash = hash * 31 + static_cast<std::uint64_t>(value);
  }
  const bool negative = std::bit_cast<std::int64_t>(hash) < 0;
  if (negative) { hash = 0 - hash; }
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::array<char, 12> encoded{};
  auto start = encoded.size();
  do {
    encoded[--start] = alphabet[hash & 63];
    hash >>= 6;
  } while (hash);
  if (negative) { encoded[--start] = '-'; }
  return QString::fromLatin1(encoded.data() + start, static_cast<qsizetype>(encoded.size() - start));
}

QJsonObject fileListRow(const engine::TorrentFileStatistics& file, std::int64_t length,
    const QString& name, qsizetype index, FileListFields fields, bool rpc2) {
  auto row = fileStatsRow(file, fields.stats, rpc2);
  if (fields.legacyBytesCompleted) { row.insert(QStringLiteral("bytesCompleted"), static_cast<qint64>(file.downloaded)); }
  if (fields.name) { row.insert(QStringLiteral("name"), name); }
  if (fields.length) { row.insert(QStringLiteral("length"), static_cast<qint64>(length)); }
  if (fields.index) { row.insert(QStringLiteral("index"), static_cast<qint64>(index)); }
  row.insert(QStringLiteral("hc"), fileRowHash(row));
  return row;
}

void addMetadata(QJsonObject& item, const std::array<QJsonValue, metadataNames.size()>& values,
    const QSet<QString>& requested, bool rpc2) {
  for (std::size_t field = 0; field < values.size(); ++field) {
    const auto name = QString::fromUtf16(fieldName(metadataNames[field], rpc2));
    if (requested.contains(name)) { item.insert(name, values[field]); }
  }
}

using TransferValues = std::array<std::optional<qint64>, transferNames.size()>;

bool addTransfers(QJsonObject& row, const TransferValues& values, const QSet<QString>& requested, bool rpc2) {
  for (std::size_t field = 0; field < values.size(); ++field) {
    const auto name = QString::fromUtf16(fieldName(transferNames[field], rpc2));
    if (!requested.contains(name)) { continue; }
    if (!values[field] || *values[field] < 0) { return false; }
    row.insert(name, *values[field]);
  }
  return true;
}

std::optional<std::int32_t> shareRatio(const ui::LibraryItem& torrent,
    const engine::ManagedDownloadStatus* observed, std::optional<bool> restoredComplete) {
  if (observed) { return observed->uploadShareRatio; }
  if (!torrent.restoredTransfer) { return {}; }
  auto totals = *torrent.restoredTransfer;
  if (totals.pendingSeedCredit) {
    if (!restoredComplete) { return {}; }
    if (*restoredComplete) { totals.received = *totals.pendingSeedCredit; }
  }
  return core::sourceQueueShareRatio(totals.received, totals.sent, totals.discarded, totals.hashFailed);
}

void addRateLimits(QJsonObject& row, const engine::TorrentRateLimits& limits,
    const QSet<QString>& requested, bool rpc2) {
  const auto kib = [](int value) { return value <= 0 ? value : std::max(1, value / 1024); };
  const std::array<QJsonValue, rateLimitNames.size()> values{
      kib(limits.download), limits.download > 0, kib(limits.upload), limits.upload > 0};
  for (std::size_t field = 0; field < values.size(); ++field) {
    const auto name = QString::fromUtf16(fieldName(rateLimitNames[field], rpc2));
    if (requested.contains(name)) { row.insert(name, values[field]); }
  }
}

struct Selection {
  bool all = false;
  QSet<qint64> ids;
  QSet<QString> hashes;

  bool matches(const QString& hash, qint64 id) const {
    return all || ids.contains(id) || hashes.contains(hash);
  }

  bool add(const QJsonValue& value) {
    if (value.isString()) {
      const auto hash = value.toString();
      if ((hash.size() != 40 && hash.size() != 64) || !std::ranges::all_of(hash, [](QChar c) {
            return (c >= u'0' && c <= u'9') || (c >= u'A' && c <= u'F') || (c >= u'a' && c <= u'f');
          })) { return false; }
      hashes.insert(hash);
      return true;
    }
    const auto id = value.toInteger(0);
    if (id <= 0) { return false; }
    ids.insert(id);
    return true;
  }
};

std::optional<Selection> select(const QJsonValue& value) {
  Selection result;
  if (value.isUndefined() || value.isNull()) { result.all = true; return result; }
  if (value.isArray()) {
    const auto items = value.toArray();
    if (items.size() > 256) { return std::nullopt; }
    for (const auto& item : items) { if (!result.add(item)) { return std::nullopt; } }
    return result;
  }
  return value.isDouble() && result.add(value) ? std::optional(std::move(result)) : std::nullopt;
}

void clearAmbiguousIds(std::vector<storage::PersistedRpcIdentity>& identities) {
  QMap<qint64, unsigned> ids;
  QMap<QString, unsigned> hashes;
  for (const auto& row : identities) {
    if (row.id && *row.id > 0) { ++ids[*row.id]; }
    if (row.hash) { ++hashes[QString::fromStdString(row.hash->hex())]; }
  }
  for (auto& row : identities) {
    if (!row.hash || !row.id || *row.id <= 0 || ids.value(*row.id) > 1 ||
        hashes.value(QString::fromStdString(row.hash->hex())) > 1) {
      row.id.reset();
    }
  }
}

QJsonObject torrentFields(const Fields& requested, bool rpc2, qint64 id, const QString& hash,
    const QJsonValue& name, qint64 size) {
  QJsonObject item;
  if (requested.id) { item.insert(QStringLiteral("id"), id); }
  if (requested.name && !name.isUndefined()) { item.insert(QStringLiteral("name"), name); }
  if (requested.hash) { item.insert(rpc2 ? QStringLiteral("hash_string") : QStringLiteral("hashString"), hash); }
  if (requested.size) { item.insert(rpc2 ? QStringLiteral("total_size") : QStringLiteral("totalSize"), size); }
  return item;
}

struct TorrentStatus {
  int transmission;
  int biglybt;
};

constexpr TorrentStatus stoppedStatus{0, 70};

std::optional<TorrentStatus> torrentStatus(const ui::LibraryItem& torrent) {
  using State = core::QueueTorrentState;
  if (!torrent.publicActivity) { return std::nullopt; }
  switch (*torrent.publicActivity) {
    case State::Waiting: return TorrentStatus{1, 0};
    case State::Preparing: return TorrentStatus{1, 20};
    case State::Checking: return TorrentStatus{2, 30};
    case State::Queued:
      if (torrent.assumedComplete) { return TorrentStatus{*torrent.assumedComplete ? 5 : 3, 75}; }
      return std::nullopt;
    case State::Downloading: return TorrentStatus{4, 50};
    case State::Seeding: return TorrentStatus{6, 60};
    case State::Stopping: return TorrentStatus{0, 65};
    case State::Stopped: return stoppedStatus;
    case State::Failed: return TorrentStatus{0, 100};
  }
  return std::nullopt;
}

void addTorrentStatus(QJsonObject& row, TorrentStatus status) {
  row.insert(QStringLiteral("status"), status.transmission);
  row.insert(QStringLiteral("status.biglybt"), status.biglybt);
}

std::optional<int> originalInteger(const core::Document& config, std::string_view key, int fallback) {
  const auto* value = config.find(key);
  if (!value) { return fallback; }
  if (value->type != core::Node::Type::Integer) { return std::nullopt; }
  return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(value->integer));
}

QJsonValue seedRatioAsJson(float ratio) {
  // Match current Java Float.toString's shortest significant decimal, using
  // the closest two-digit decimal if a single digit would round-trip.
  std::array<char, 64> text;
  const auto end = text.data() + text.size();
  auto encoded = std::to_chars(text.data(), end, ratio, std::chars_format::scientific);
  if (encoded.ec == std::errc{} &&
      std::string_view(text.data(), encoded.ptr - text.data()).find('.') == std::string_view::npos) {
    encoded = std::to_chars(text.data(), end, ratio, std::chars_format::scientific, 1);
  }
  double decimal = ratio;
  if (encoded.ec == std::errc{}) {
    const auto decoded = std::from_chars(text.data(), encoded.ptr, decimal);
    if (decoded.ec != std::errc{}) { return static_cast<double>(ratio); }
  }
  return decimal;
}

bool seedRatioUnderflows(std::string_view text, bool hexadecimal) {
  const auto separator = text.find_first_of(hexadecimal ? "pP" : "eE");
  const auto significand = text.substr(0, separator);
  const auto firstNonzero = significand.find_first_not_of("0.");
  if (firstNonzero == std::string_view::npos) { return true; }
  const auto decimalPoint = std::min(significand.find('.'), significand.size());
  const auto place = static_cast<std::int64_t>(decimalPoint) - static_cast<std::int64_t>(firstNonzero) -
      (firstNonzero < decimalPoint ? 1 : 0);
  std::int64_t exponent = 0;
  if (separator != std::string_view::npos) {
    auto digits = text.substr(separator + 1);
    if (digits.starts_with('+')) { digits.remove_prefix(1); }
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), exponent);
    if (parsed.ec == std::errc::result_out_of_range) { return digits.starts_with('-'); }
  }
  // This runs only after a valid literal is outside binary32's range.
  return exponent < -place * (hexadecimal ? 4 : 1);
}

QJsonValue originalSeedRatio(const core::Document& config) {
  const auto* value = config.find("Stop Ratio");
  if (!value) { return 0; }
  if (value->type == core::Node::Type::Integer) { return seedRatioAsJson(static_cast<float>(value->integer)); }
  if (value->type != core::Node::Type::Bytes) { return 0; }

  // ConfigurationManager exposes the original binary32 setting and defaults
  // missing or invalid values to zero. The queue policy has its own range rules.
  auto text = value->bytes;
  while (!text.empty() && static_cast<unsigned char>(text.front()) <= 32) { text.remove_prefix(1); }
  while (!text.empty() && static_cast<unsigned char>(text.back()) <= 32) { text.remove_suffix(1); }
  const bool negative = text.starts_with('-');
  if (negative || text.starts_with('+')) { text.remove_prefix(1); }
  // The original encoder can emit non-finite literals, which are invalid JSON.
  // Keep them distinct from the default numeric zero in a valid response.
  if (text == "NaN" || text == "Infinity") { return QJsonValue::Null; }
  if (!text.empty() && std::string_view("fFdD").find(text.back()) != std::string_view::npos) {
    text.remove_suffix(1);
  }
  auto format = std::chars_format::general;
  if (text.starts_with("0x") || text.starts_with("0X")) {
    text.remove_prefix(2);
    if (text.find_first_of("pP") == std::string_view::npos) { return 0; }
    format = std::chars_format::hex;
  }
  if (text.empty() || text.starts_with('+') || text.starts_with('-')) { return 0; }
  float ratio = 0;
  const auto end = text.data() + text.size();
  const auto result = std::from_chars(text.data(), end, ratio, format);
  if (result.ptr != end) { return 0; }
  if (result.ec == std::errc::result_out_of_range) {
    return seedRatioUnderflows(text, format == std::chars_format::hex) ? QJsonValue(0) : QJsonValue(QJsonValue::Null);
  }
  if (result.ec != std::errc{} || !std::isfinite(ratio)) { return 0; }
  return seedRatioAsJson(negative ? -ratio : ratio);
}

QJsonObject savedSessionFields(const core::Document& config) {
  QJsonObject fields;
  const auto insertInt = [&](const QString& alias, std::string_view original, int fallback) {
    if (const auto value = originalInteger(config, original, fallback)) { fields.insert(alias, *value); }
  };
  if (const auto* path = config.find("Default save path"); path && path->type == core::Node::Type::Bytes) {
    const auto name = QString::fromUtf8(path->bytes.data(), static_cast<qsizetype>(path->bytes.size()));
    fields.insert(QStringLiteral("download-dir"), name);
    fields.insert(QStringLiteral("incomplete-dir"), name);
  }
  insertInt(QStringLiteral("peer-port"), "TCP.Listen.Port", 6881);
  if (const auto random = originalInteger(config, "Listen.Port.Randomize.Enable", 0)) {
    fields.insert(QStringLiteral("peer-port-random-on-start"), *random != 0);
  }
  if (const auto encryption = originalInteger(config, "network.transport.encrypted.require", 0)) {
    fields.insert(QStringLiteral("encryption"), *encryption ? QStringLiteral("required") : QStringLiteral("preferred"));
  }
  const auto downloads = originalInteger(config, "max downloads", 4);
  const auto active = originalInteger(config, "max active torrents", 4);
  if (downloads) {
    fields.insert(QStringLiteral("download-queue-size"), *downloads);
    fields.insert(QStringLiteral("download-queue-enabled"), *downloads > 0);
  }
  if (active) { fields.insert(QStringLiteral("active-queue-size"), *active); }
  if (downloads && active) {
    const auto seeds = static_cast<std::uint32_t>(*downloads) - static_cast<std::uint32_t>(*active);
    fields.insert(QStringLiteral("seed-queue-size"), std::bit_cast<std::int32_t>(seeds));
  }
  fields.insert(QStringLiteral("seed-queue-enabled"), true);
  if (const auto limit = originalInteger(config, "Max Download Speed KBs", 0)) {
    fields.insert(QStringLiteral("speed-limit-down-enabled"), *limit != 0);
    if (*limit > 0) { fields.insert(QStringLiteral("speed-limit-down"), *limit); }
    else { insertInt(QStringLiteral("speed-limit-down"), "config.ui.speed.partitions.manual.download.last", 0); }
  }
  if (const auto rename = originalInteger(config, "Rename Incomplete Files", 0)) {
    fields.insert(QStringLiteral("rename-partial-files"), *rename != 0);
  }
  insertInt(QStringLiteral("peer-limit-global"), "Max.Peer.Connections.Total", 250);
  insertInt(QStringLiteral("peer-limit-per-torrent"), "Max.Peer.Connections.Per.Torrent", 50);
  if (const auto stopped = originalInteger(config, startStopped, 0)) {
    fields.insert(QStringLiteral("start-added-torrents"), *stopped == 0);
  }
  return fields;
}
} // namespace

LocalRpcService::LocalRpcService(const storage::ProfileLease& lease, std::string originalPluginDirectory,
    Library library, CurrentStatistics statistics, CumulativeStatistics cumulative,
    AuthorizeWrite authorizeWrite, TorrentMetadata metadata, ManagedDownloads managedDownloads, PeerActivity peerActivity,
    ControlDownloads controlDownloads, TorrentCommand recheckDownloads,
    TorrentCommand removeDownloads, TorrentCommand reannounceDownloads,
    SetTorrentRates setTorrentRates, AllocateIdentity allocateIdentity,
    StoppedPublishedScrapeFailed stoppedPublishedScrapeFailed, TorrentPeers torrentPeers, TorrentActivity torrentActivity)
    : lease_(lease), originalPluginDirectory_(std::move(originalPluginDirectory)), library_(std::move(library)),
      currentStatistics_(std::move(statistics)), cumulativeStatistics_(std::move(cumulative)),
      authorizeWrite_(std::move(authorizeWrite)), metadata_(std::move(metadata)),
      managedDownloads_(std::move(managedDownloads)), peerActivity_(std::move(peerActivity)),
      controlDownloads_(std::move(controlDownloads)),
      recheckDownloads_(std::move(recheckDownloads)), removeDownloads_(std::move(removeDownloads)),
      reannounceDownloads_(std::move(reannounceDownloads)),
      setTorrentRates_(std::move(setTorrentRates)), allocateIdentity_(std::move(allocateIdentity)),
      stoppedPublishedScrapeFailed_(std::move(stoppedPublishedScrapeFailed)), torrentPeers_(std::move(torrentPeers)), torrentActivity_(std::move(torrentActivity)) {}

bool LocalRpcService::start(quint16 port, rpc::HttpCredentials credentials) {
  return lease_.valid() && library_ && listener_.start(port, std::move(credentials),
      [this](const rpc::Call& call) { return dispatch(call); });
}

void LocalRpcService::poll() {
  loop_.processEvents(QEventLoop::AllEvents, QDeadlineTimer(5));
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

std::optional<qint64> LocalRpcService::captureRemovedTorrentId(
    const core::TorrentHash& hash, std::stop_token stop) const noexcept {
  try {
    const auto source = storage::readRpcProfileSnapshot(lease_, originalPluginDirectory_, stop);
    if (!source || !source->library.inventoryIssues.empty() || source->library.cacheWarning ||
        !source->library.cacheIssues.empty() || std::ranges::any_of(source->issues, [](const auto& issue) {
          return issue.scope != storage::RpcProfileIssue::Scope::Counter;
        })) { return std::nullopt; }
    const auto& identities = source->identities;
    const auto selected = std::ranges::find(identities, std::optional{hash}, &storage::PersistedRpcIdentity::hash);
    if (selected == identities.end() || selected->archived || !selected->id || *selected->id <= 0 ||
        std::ranges::count(identities, selected->hash, &storage::PersistedRpcIdentity::hash) != 1 ||
        std::ranges::count(identities, selected->id, &storage::PersistedRpcIdentity::id) != 1) {
      return std::nullopt;
    }
    return *selected->id;
  } catch (const std::exception&) {
    return std::nullopt; // An RPC observation must not prevent the approved file operation.
  }
}

void LocalRpcService::noteRemovedTorrent(qint64 id) noexcept {
  const auto end = pendingRemovals_.begin() + pendingRemovalCount_;
  if (std::ranges::find(std::ranges::subrange(pendingRemovals_.begin(), end), id, &PendingRemoval::id) != end) { return; }
  if (pendingRemovalCount_ == pendingRemovals_.size()) {
    std::shift_left(pendingRemovals_.begin(), end, 1);
  } else {
    ++pendingRemovalCount_;
  }
  pendingRemovals_[pendingRemovalCount_ - 1] = {id, ++removalSequence_};
}

rpc::DispatchResult LocalRpcService::sessionStatistics(const rpc::Call& call) const {
  const auto currentKey = call.jsonrpc2 ? QStringLiteral("current_stats") : QStringLiteral("current-stats");
  const auto cumulativeKey = call.jsonrpc2 ? QStringLiteral("cumulative_stats") : QStringLiteral("cumulative-stats");
  const auto requested = call.arguments.value(QStringLiteral("fields"));
  const auto selection = requested.isUndefined() ? QJsonArray{currentKey, cumulativeKey} : requested.toArray();
  if (selection.isEmpty() || selection.size() > 16 || !std::ranges::all_of(selection,
      [&](const QJsonValue& field) { return field.toString() == currentKey || field.toString() == cumulativeKey; })) {
    return failure(QStringLiteral("Select the supported current or cumulative session statistics fields."));
  }
  const auto filesKey = call.jsonrpc2 ? QStringLiteral("files_added") : QStringLiteral("filesAdded");
  const auto values = [&](const TransferStatistics& data) {
    return QJsonObject{
        {call.jsonrpc2 ? QStringLiteral("uploaded_bytes") : QStringLiteral("uploadedBytes"), data.uploadedBytes},
        {call.jsonrpc2 ? QStringLiteral("downloaded_bytes") : QStringLiteral("downloadedBytes"), data.downloadedBytes},
        {call.jsonrpc2 ? QStringLiteral("seconds_active") : QStringLiteral("secondsActive"), data.secondsActive}};
  };
  QJsonObject result;
  if (selection.contains(currentKey)) {
    const auto data = currentStatistics_ ? currentStatistics_() : std::nullopt;
    if (!data) { return failure(QStringLiteral("The current transfer statistics are unavailable.")); }
    const auto ratio = data->downloadedBytes == 0 ?
        (data->uploadedBytes == 0 ? 1.0f : std::numeric_limits<float>::max()) :
        static_cast<float>(data->uploadedBytes) / static_cast<float>(data->downloadedBytes);
    auto current = values(*data);
    current.insert(QStringLiteral("ratio"), static_cast<double>(ratio));
    current.insert(filesKey, 0);
    result.insert(currentKey, current);
  }
  if (selection.contains(cumulativeKey)) {
    const auto data = cumulativeStatistics_ ? cumulativeStatistics_() : std::nullopt;
    const auto config = storage::ConfigFile::load(lease_, "biglybt.config", storage::ApplicationSettingsLimits);
    if (!data || !config || config->recoverySource() != storage::RecoverySource::Primary) {
      return failure(QStringLiteral("The cumulative transfer statistics are unavailable."));
    }
    const auto sessionCount = originalInteger(config->document(), "locale.set.complete.count", 0);
    auto historyCount = data->filesAdded;
    if (!historyCount) {
      const auto active = originalInteger(config->document(), "download.history.active.size", 0);
      const auto dead = originalInteger(config->document(), "download.history.dead.size", 0);
      if (active && dead) {
        const auto total = static_cast<std::uint32_t>(*active) + static_cast<std::uint32_t>(*dead);
        historyCount = std::bit_cast<std::int32_t>(total);
      }
    }
    if (!sessionCount || !historyCount) {
      return failure(QStringLiteral("Original cumulative statistics settings are unavailable."));
    }
    auto cumulative = values(data->totals);
    cumulative.insert(filesKey, *historyCount);
    cumulative.insert(call.jsonrpc2 ? QStringLiteral("session_count") : QStringLiteral("sessionCount"), *sessionCount);
    result.insert(cumulativeKey, cumulative);
  }
  return result;
}

rpc::DispatchResult LocalRpcService::sessionSettings(const rpc::Call& call) const {
  const auto requested = call.arguments.value(QStringLiteral("fields"));
  const auto fields = requested.toArray();
  if (!requested.isUndefined() && (fields.isEmpty() || fields.size() > 32)) {
    return failure(QStringLiteral("Select the supported saved session settings fields."));
  }
  const auto original = storage::ConfigFile::load(lease_, "biglybt.config", storage::ApplicationSettingsLimits);
  if (!original || original->recoverySource() != storage::RecoverySource::Primary) {
    return failure(QStringLiteral("The original session settings are unavailable."));
  }
  auto values = savedSessionFields(original->document());
  auto version = QCoreApplication::applicationVersion();
  if (version.isEmpty()) { version = QStringLiteral("Source"); }
  // The JSON-RPC 2 browser compatibility field includes the hexadecimal revision.
  if (call.jsonrpc2) { version += QStringLiteral(" (a)"); }
  values.insert(QStringLiteral("version"), version);
  QJsonObject selected;
  if (requested.isUndefined()) {
    if (!call.jsonrpc2) { return values; }
    for (auto field = values.constBegin(); field != values.constEnd(); ++field) {
      auto name = field.key();
      selected.insert(name.replace(u'-', u'_'), field.value());
    }
    return selected;
  }
  for (const auto& field : fields) {
    const auto name = field.toString();
    auto originalName = name;
    if (call.jsonrpc2 && !name.contains(u'-')) { originalName.replace(u'_', u'-'); }
    else if (call.jsonrpc2) { return failure(QStringLiteral("Select the supported saved session settings fields.")); }
    const auto found = values.constFind(originalName);
    if (found == values.constEnd()) { return failure(QStringLiteral("A requested session setting is unsupported or unavailable.")); }
    selected.insert(name, found.value());
  }
  return selected;
}

std::optional<storage::ConfigFile> LocalRpcService::authorizedSettings() const {
  if (!authorizeWrite_) { return std::nullopt; }
  auto file = storage::ConfigFile::load(lease_, "biglybt.config", storage::ApplicationSettingsLimits);
  if (!file || file->recoverySource() != storage::RecoverySource::Primary || !authorizeWrite_(*file)) {
    return std::nullopt;
  }
  return std::move(*file);
}

rpc::DispatchResult LocalRpcService::writeSessionSettings(const rpc::Call& call) const {
  const auto access = lease_.sourceAccess(true);
  if (!access) { return permission(); }
  auto file = authorizedSettings();
  if (!file) { return permission(); }
  const auto key = call.jsonrpc2 ? QStringLiteral("start_added_torrents") : QStringLiteral("start-added-torrents");
  const auto value = call.arguments.value(key);
  if (call.arguments.size() != 1 || !value.isBool()) {
    return failure(QStringLiteral("Supply the supported start-added-torrents boolean setting."));
  }
  const auto prior = originalInteger(file->document(), startStopped, 0);
  if (!prior) { return failure(QStringLiteral("The original start-added-torrents setting is unavailable.")); }
  const bool stopped = !value.toBool();
  if ((*prior != 0) == stopped) { return QJsonObject{}; }
  if (!file->document().replaceValue(startStopped, stopped ? "i1e" : "i0e") || !file->save(lease_)) {
    return failure(QStringLiteral("The original start-added-torrents setting could not be saved."));
  }
  return QJsonObject{};
}

std::expected<void, storage::Error> LocalRpcService::refreshInventory(quint64 revision, bool force) {
  if (!force && revision_ == revision) { return {}; }
  auto saved = storage::readRpcProfileSnapshot(lease_, originalPluginDirectory_);
  if (!saved) { return std::unexpected(saved.error()); }
  clearAmbiguousIds(saved->identities);
  persistedIds_.clear();
  hiddenLowNoise_.clear();
  hiddenInventory_.clear();
  metadataDownloads_.clear();
  persistedForce_.clear();
  persistedAdded_.clear();
  persistedInactiveActivity_.clear();
  archived_.clear();
  for (auto& identity : saved->identities) {
    if (identity.archived) {
      if (!saved->hideArchived && identity.archive) { archived_.push_back(std::move(identity)); }
    } else if (identity.hash) {
      const auto hash = QString::fromStdString(identity.hash->hex());
      if (identity.metadataDownload) { metadataDownloads_.insert(hash); }
      if (saved->hideLowNoise && identity.lowNoise.value_or(true)) {
        hiddenLowNoise_.insert(hash);
        if (!identity.metadataDownload) { hiddenInventory_.insert(hash); }
      }
      if (!identity.id) { continue; }
      persistedIds_.insert(hash, *identity.id);
      if (identity.addedMillis) { persistedAdded_.insert(hash, *identity.addedMillis); }
      if (identity.inactiveActivityMillis) { persistedInactiveActivity_.insert(hash, *identity.inactiveActivityMillis); }
    }
  }
  for (const auto& row : saved->library.items) {
    if (!row.saved.hash) { continue; }
    const auto hash = QString::fromStdString(row.saved.hash->hex());
    if (persistedIds_.contains(hash)) { persistedForce_.insert(hash, row.saved.forceStart); }
  }
  revision_ = revision;
  return {};
}

rpc::DispatchResult LocalRpcService::controlTorrents(const rpc::Call& call, core::DownloadAction action) {
  if (!controlDownloads_) { return permission(); }
  QString archivedFailure;
  if (call.method.startsWith(u"queue-move-")) {
    archivedFailure = QStringLiteral("Restore the selected archived torrent before moving it.");
  } else if (action != core::DownloadAction::Stop) {
    archivedFailure = QStringLiteral("Restore the selected archived torrent before starting it.");
  }
  return applyTorrentCommand(call, [this, action](ui::DownloadTargets targets) {
    return controlDownloads_(std::move(targets), action);
  }, std::move(archivedFailure));
}

rpc::DispatchResult LocalRpcService::applyTorrentCommand(const rpc::Call& call,
    const TorrentCommand& command, QString archivedFailure, qsizetype arguments) {
  if (!command || !authorizedSettings()) { return permission(); }
  const auto selected = select(call.arguments.value(QStringLiteral("ids")));
  if (call.method == u"torrent-remove") {
    const auto key = call.jsonrpc2 ? QStringLiteral("delete_local_data") : QStringLiteral("delete-local-data");
    if (const auto setting = call.arguments.constFind(key); setting != call.arguments.constEnd()) {
      if (!setting->isBool() || setting->toBool()) {
        return failure(QStringLiteral("RPC removal supports keeping the local data."));
      }
      ++arguments;
    }
  }
  if (!selected || selected->all || call.arguments.size() != arguments) {
    return failure(QStringLiteral("Supply explicit torrent IDs for this command."));
  }
  const auto current = library_();
  if (!current || !current->revision || current->items.size() > 256) {
    return failure(QStringLiteral("The current local RPC inventory is unavailable."));
  }
  const auto loaded = refreshInventory(current->revision, true);
  if (!loaded) { return failure(QString::fromStdString(loaded.error().message).left(512)); }
  const bool visibleInIdOrder = call.method == u"torrent-reannounce" || call.method.startsWith(u"queue-move-");
  ui::DownloadTargets targets;
  for (const auto& torrent : current->items) {
    if (visibleInIdOrder && hiddenLowNoise_.contains(torrent.hash)) { continue; }
    const auto id = persistedIds_.value(torrent.hash, 0);
    if (!selected->matches(torrent.hash, id)) { continue; }
    if (id <= 0) { return failure(QStringLiteral("A selected torrent needs a unique current RPC ID.")); }
    targets.push_back({torrent.hash, current->revision});
  }
  if (!archivedFailure.isEmpty() && std::ranges::any_of(archived_, [&](const auto& archive) {
        return archive.hash && selected->matches(QString::fromStdString(archive.hash->hex()), archive.id.value_or(0));
      })) {
    return failure(std::move(archivedFailure));
  }
  if (targets.empty()) { return QJsonObject{}; }
  if (visibleInIdOrder) {
    std::ranges::sort(targets, {}, [this](const ui::Target& target) { return persistedIds_.value(target.hash); });
  }
  const auto applied = command(std::move(targets));
  if (!applied) { return failure(QString::fromStdString(applied.error().message).left(512)); }
  return QJsonObject{};
}

rpc::DispatchResult LocalRpcService::setTorrentRateLimits(const rpc::Call& call) {
  if (!setTorrentRates_ || !authorizedSettings()) { return permission(); }
  RateChanges changes;
  qsizetype arguments = 1;
  for (std::size_t direction = 0; direction < changes.size(); ++direction) {
    const auto limit = call.arguments.value(QString::fromUtf16(fieldName(rateLimitNames[direction * 2], call.jsonrpc2)));
    const auto flag = call.arguments.value(QString::fromUtf16(fieldName(rateLimitNames[direction * 2 + 1], call.jsonrpc2)));
    const auto value = limit.toInteger(-1);
    if ((!limit.isUndefined() && (value < 0 || value > std::numeric_limits<int>::max())) ||
        (!flag.isUndefined() && !flag.isBool())) {
      return failure(QStringLiteral("Supply supported integer torrent rate limits and boolean flags."));
    }
    arguments += !limit.isUndefined();
    arguments += !flag.isUndefined();
    // The original setter accepts bytes per second. A disabled flag clears
    // the direction even when the request omits its size.
    if (flag.isBool() && !flag.toBool()) { changes[direction] = 0; }
    else if (flag.toBool() && !limit.isUndefined()) { changes[direction] = static_cast<int>(value); }
  }
  return applyTorrentCommand(call, [this, &changes](ui::DownloadTargets targets) {
    return setTorrentRates_(std::move(targets), changes);
  }, {}, arguments);
}

rpc::DispatchResult LocalRpcService::dispatch(const rpc::Call& call) {
  if (call.method == u"session-set") { return writeSessionSettings(call); }
  if (call.method == u"torrent-stop") { return controlTorrents(call, core::DownloadAction::Stop); }
  if (call.method == u"torrent-start") { return controlTorrents(call, core::DownloadAction::Start); }
  if (call.method == u"torrent-start-now") { return controlTorrents(call, core::DownloadAction::ForceStart); }
  if (call.method == u"torrent-set") { return setTorrentRateLimits(call); }
  if (call.method == u"queue-move-top") { return controlTorrents(call, core::DownloadAction::MoveTop); }
  if (call.method == u"queue-move-bottom") { return controlTorrents(call, core::DownloadAction::MoveBottom); }
  if (call.method == u"queue-move-up") { return controlTorrents(call, core::DownloadAction::MoveUp); }
  if (call.method == u"queue-move-down") { return controlTorrents(call, core::DownloadAction::MoveDown); }
  if (call.method == u"torrent-reannounce") { return applyTorrentCommand(call, reannounceDownloads_, {}); }
  if (call.method == u"torrent-remove") {
    return applyTorrentCommand(call, removeDownloads_,
        QStringLiteral("Restore the selected archived torrent before removing it."));
  }
  if (call.method == u"torrent-verify") {
    return applyTorrentCommand(call, recheckDownloads_,
        QStringLiteral("Restore the selected archived torrent before verifying it."));
  }
  if (call.method == u"session-get") { return sessionSettings(call); }
  if (call.method == u"session-stats") { return sessionStatistics(call); }
  if (call.method != u"torrent-get") { return permission(); }
  const auto requested = fields(call);
  const auto ids = call.arguments.value(QStringLiteral("ids"));
  const bool recent = ids == QStringLiteral("recently-active") || ids == QStringLiteral("recently_active");
  if (recent && !pendingRecentReply_.expired()) {
    return failure(QStringLiteral("A recently active reply is still being written."));
  }
  const auto selected = select(recent ? QJsonValue(QJsonValue::Null) : ids);
  const auto format = call.arguments.value(QStringLiteral("format"));
  const bool table = format.toString().compare(u"table", Qt::CaseInsensitive) == 0;
  if (!requested || !selected ||
      (!table && !format.isUndefined() && format.toString().compare(u"objects", Qt::CaseInsensitive) != 0)) {
    return failure(QStringLiteral("Select supported torrent fields and IDs."));
  }
  const auto peerFields = requested->peers ? peerDetailFields(call) : std::optional{QSet<QString>{}};
  if (!peerFields) { return failure(QStringLiteral("Peer fields must be a list of strings.")); }
  const auto fileListSelection = requested->files ? fileListFields(call) : std::optional{FileListFields{}};
  auto mapPerFile = call.arguments.value(QStringLiteral("mapPerFile"));
  if (call.jsonrpc2 && mapPerFile.isUndefined()) { mapPerFile = call.arguments.value(QStringLiteral("map_per_file")); }
  const bool fileTables = !mapPerFile.toBool(true);
  if (!fileListSelection) { return failure(QStringLiteral("File fields must be a list.")); }
  const auto filterList = requested->files ? fileListFilters(call) : std::optional{QMap<qint64, FileListFilter>{}};
  if (!filterList) { return failure(QStringLiteral("The file indices or file hashes are invalid or exceed their limit.")); }
  const FileListFilter noFilter;
  const auto filesFor = [&](qint64 id) -> const FileListFilter& {
    const auto found = filterList->constFind(id);
    return found == filterList->cend() ? noFilter : *found;
  };
  const auto current = library_();
  if (!current || !current->revision || current->items.size() > 256) {
    return failure(QStringLiteral("The current local RPC inventory is unavailable."));
  }
  const auto loaded = refreshInventory(current->revision, false);
  if (!loaded) { return failure(QString::fromStdString(loaded.error().message).left(512)); }
  if (selected->hashes.size() == 1 && selected->ids.isEmpty() && allocateIdentity_) {
    const auto& hash = *selected->hashes.cbegin();
    using Member = storage::RpcIdentityMember;
    const auto archiveHasHash = [&](const auto& row) { return row.hash && QString::fromStdString(row.hash->hex()) == hash; };
    std::optional<Member> member;
    const auto torrent = std::ranges::find(current->items, hash, &ui::LibraryItem::hash);
    if (torrent != current->items.end() && !hiddenInventory_.contains(hash) && !persistedIds_.contains(hash)) { member = Member::Stopped; }
    else if (const auto archived = std::ranges::find_if(archived_, archiveHasHash);
        archived != archived_.end() && !archived->id) { member = Member::Archived; }

    if (member && authorizedSettings()) {
      const auto id = allocateIdentity_({hash, current->revision}, originalPluginDirectory_, *member);
      if (!id) { return failure(QString::fromStdString(id.error().message).left(512)); }
      const auto refreshed = refreshInventory(current->revision, true);
      const auto persistent = *member == Member::Stopped ? persistedIds_.value(hash) == *id :
          std::ranges::any_of(archived_, [&](const auto& row) { return archiveHasHash(row) && row.id == *id; });
      if (!refreshed || !persistent) { return failure(QStringLiteral("The saved RPC identity could not be confirmed.")); }
    }
  }
  const auto forceName = call.jsonrpc2 ? QStringLiteral("is_forced") : QStringLiteral("isForced");
  const auto positionName = call.jsonrpc2 ? QStringLiteral("queue_position") : QStringLiteral("queuePosition");
  const auto addedName = call.jsonrpc2 ? QStringLiteral("added_date") : QStringLiteral("addedDate");
  const auto directoryName = call.jsonrpc2 ? QStringLiteral("download_dir") : QStringLiteral("downloadDir");
  const auto selectedSizeName = call.jsonrpc2 ? QStringLiteral("size_when_done") : QStringLiteral("sizeWhenDone");
  const auto selectedRemainingName = call.jsonrpc2 ? QStringLiteral("left_until_done") : QStringLiteral("leftUntilDone");
  const auto selectedPercentName = call.jsonrpc2 ? QStringLiteral("percent_done") : QStringLiteral("percentDone");
  const bool wantsProgress = requested->selectedSize || requested->selectedRemaining || requested->selectedPercent;
  const auto haveValidName = call.jsonrpc2 ? QStringLiteral("have_valid") : QStringLiteral("haveValid");
  const auto desiredAvailableName = call.jsonrpc2 ? QStringLiteral("desired_available") : QStringLiteral("desiredAvailable");
  const auto haveUncheckedName = call.jsonrpc2 ? QStringLiteral("have_unchecked") : QStringLiteral("haveUnchecked");
  const auto finishedName = call.jsonrpc2 ? QStringLiteral("is_finished") : QStringLiteral("isFinished");
  const auto ratioName = call.jsonrpc2 ? QStringLiteral("upload_ratio") : QStringLiteral("uploadRatio");
  const auto corruptName = call.jsonrpc2 ? QStringLiteral("corrupt_ever") : QStringLiteral("corruptEver");
  const auto startedName = call.jsonrpc2 ? QStringLiteral("start_date") : QStringLiteral("startDate");
  const auto activityName = call.jsonrpc2 ? QStringLiteral("activity_date") : QStringLiteral("activityDate");
  const auto relativeActivityName = call.jsonrpc2 ? QStringLiteral("activity_date_relative") : QStringLiteral("activityDateRelative");
  const bool wantsActivity = requested->activity || requested->activityRelative;
  const auto recheckName = call.jsonrpc2 ? QStringLiteral("recheck_progress") : QStringLiteral("recheckProgress");
  const auto stalledName = call.jsonrpc2 ? QStringLiteral("is_stalled") : QStringLiteral("isStalled");
  const auto errorStringName = call.jsonrpc2 ? QStringLiteral("error_string") : QStringLiteral("errorString");
  const bool wantsErrors = requested->error || requested->errorString;
  const auto addError = [&](QJsonObject& row, int code, const QString& message) {
    if (requested->error) { row.insert(QStringLiteral("error"), code); }
    if (requested->errorString) { row.insert(errorStringName, message); }
  };
  const auto ratioLimitName = call.jsonrpc2 ? QStringLiteral("seed_ratio_limit") : QStringLiteral("seedRatioLimit");
  const auto ratioModeName = call.jsonrpc2 ? QStringLiteral("seed_ratio_mode") : QStringLiteral("seedRatioMode");
  const auto fileStatsName = call.jsonrpc2 ? QStringLiteral("file_stats") : QStringLiteral("fileStats");
  const auto fileFields = requested->fileStats ? fileStatsFields(call) : std::optional{FileStatsFields{}};
  if (!fileFields) { return failure(QStringLiteral("File statistics fields must be a list.")); }
  const bool wantsFileBytes = (requested->fileStats && fileFields->downloaded) ||
      (requested->files && fileListSelection->stats.downloaded);
  const bool wantsFileWanted = (requested->fileStats && fileFields->wanted) ||
      (requested->files && fileListSelection->stats.wanted);
  const bool wantsPieceSamples = wantsProgress || wantsFileBytes || requested->haveValid;
  const bool wantsFileState = wantsPieceSamples || requested->fileStats || wantsFileWanted;
  const bool wantsLimits = !requested->rateLimits.isEmpty();
  const bool wantsPeerActivity = !requested->peerActivity.isEmpty();
  const bool wantsPeers = !requested->peerCounts.isEmpty() || wantsPeerActivity;
  const bool needsManaged = wantsFileState || requested->desiredAvailable || wantsLimits || requested->force || requested->uploadRatio ||
      requested->corrupt || requested->started ||
      !requested->transfers.isEmpty();
  const bool wantsManagedProgress = requested->eta || requested->recheckProgress;
  const bool observesManaged = needsManaged || wantsActivity || requested->position || wantsPeers || requested->peers || wantsManagedProgress ||
      requested->stalled || wantsErrors;
  const auto managed = observesManaged && managedDownloads_ ? managedDownloads_(requested->eta) :
      std::vector<engine::ManagedDownloadStatus>{};
  QMap<QString, const engine::ManagedDownloadStatus*> activeDownloads;
  for (const auto& item : managed) {
    if (item.retained && item.admission) { activeDownloads.insert(QString::fromStdString(item.hash.hex()), &item); }
  }

  int remainingProgressPieces = 2000000;
  std::size_t remainingFileCensus = MaximumFileRows;
  std::size_t remainingFileSelections = MaximumFileRows;
  std::size_t remainingFileNameBytes = 32 * 1024 * 1024;
  std::size_t remainingFileRows = MaximumFileRows;
  qsizetype remainingDetailBytes = call.resultByteBudget.value_or(1024 * 1024);
  const auto fileKeysName = call.jsonrpc2 ? QStringLiteral("file_keys") : QStringLiteral("fileKeys");
  const auto chargeDetailBytes = [&](qsizetype bytes) {
    if (bytes > remainingDetailBytes) { return false; }
    remainingDetailBytes -= bytes;
    return true;
  };
  const auto appendFileValue = [&](QJsonArray& rows, QJsonValue value) {
    if (remainingFileRows == 0) { return false; }
    const auto document = value.isArray() ? QJsonDocument(value.toArray()) : QJsonDocument(value.toObject());
    if (!chargeDetailBytes(document.toJson(QJsonDocument::Compact).size() + 1)) { return false; }
    --remainingFileRows;
    rows.push_back(std::move(value));
    return true;
  };
  const auto appendFileRow = [&](QJsonArray& rows, QJsonObject row, const FileListFilter& filter,
      std::size_t offset, QJsonObject* tableParent = nullptr) {
    if (filter.unchanged(offset, row)) { return true; }
    if (!tableParent) { return appendFileValue(rows, std::move(row)); }
    const auto keys = row.keys();
    if (rows.isEmpty()) {
      const auto header = QJsonArray::fromStringList(keys);
      const auto bytes = QJsonDocument(QJsonObject{{fileKeysName, header}}).toJson(QJsonDocument::Compact).size();
      if (!chargeDetailBytes(bytes)) { return false; }
      tableParent->insert(fileKeysName, header);
    }
    QJsonArray values;
    for (const auto& key : keys) { values.push_back(row.value(key)); }
    return appendFileValue(rows, std::move(values));
  };
  const auto countFileSelections = [&](std::size_t count) {
    if (count > remainingFileSelections) { return false; }
    remainingFileSelections -= count;
    return true;
  };
  std::size_t remainingTrackerBytes = 1024 * 1024;
  std::size_t remainingPeerConnections = 20000;
  std::size_t remainingPeerRows = 1024;
  std::size_t remainingPeerVisits = 20000;
  QJsonValue sessionSeedRatio = QJsonValue::Undefined;
  std::vector<std::pair<qint64, QJsonObject>> rows;
  for (const auto& torrent : current->items) {
    if (hiddenInventory_.contains(torrent.hash)) { continue; }
    const auto id = persistedIds_.value(torrent.hash, 0);
    if (!selected->matches(torrent.hash, id)) { continue; }
    if (id <= 0) { return failure(QStringLiteral("A selected torrent needs a unique current RPC ID.")); }
    const bool savedMetadataDownload = metadataDownloads_.contains(torrent.hash);
    if (requested->size && !savedMetadataDownload && (!torrent.bytes || *torrent.bytes < 0)) {
      return failure(QStringLiteral("A selected torrent size is unavailable."));
    }
    auto item = torrentFields(*requested, call.jsonrpc2, id, torrent.hash, torrent.name, torrent.bytes.value_or(0));
    if (requested->haveUnchecked) { item.insert(haveUncheckedName, 0); }
    if (requested->finished) { item.insert(finishedName, false); }
    if (requested->status) {
      const auto status = torrentStatus(torrent);
      if (!status) { return failure(QStringLiteral("A selected torrent's current status is unavailable.")); }
      addTorrentStatus(item, *status);
    }
    const auto* observed = activeDownloads.value(torrent.hash, nullptr);
    const bool mismatchedAdmission = observed ? observed->admission != torrent.providerAdmission : torrent.providerAdmission != 0;
    const bool observationFailed = observed && observed->failure.has_value();
    if (wantsErrors) {
      if (mismatchedAdmission) {
        return failure(QStringLiteral("The selected torrent's current error observation is unavailable."));
      }
      auto localError = torrent.localError;
      if (observationFailed && !observed->failure->message.empty()) {
        const auto& message = observed->failure->message;
        localError = message.size() <= MaximumRpcLocalErrorBytes ? QString::fromStdString(message) : QString{};
      }
      const auto failedSavedScrape = [&]() -> std::optional<bool> {
        if (torrent.rpcFailedScrape) { return true; }
        if (!stoppedPublishedScrapeFailed_ || (torrent.publicActivity != core::QueueTorrentState::Stopped &&
            torrent.publicActivity != core::QueueTorrentState::Failed)) { return false; }
        const auto hash = core::TorrentHash::parse(QByteArray::fromHex(torrent.hash.toLatin1()).toStdString());
        return hash ? stoppedPublishedScrapeFailed_(*hash) : std::nullopt;
      };
      if (localError) {
        if (requested->errorString && localError->isEmpty()) {
          return failure(QStringLiteral("The selected torrent's local error text is unavailable."));
        }
        addError(item, 3, *localError);
      } else if ((observed && !observed->rpcTrackerError) || (!observed && failedSavedScrape().value_or(true))) {
        return failure(QStringLiteral("The selected torrent's tracker error observation is unavailable."));
      } else if (observed) {
        const auto& error = *observed->rpcTrackerError;
        if (requested->errorString && !error.message) {
          return failure(QStringLiteral("The selected torrent's tracker error text is unavailable."));
        }
        addError(item, error.code, error.message ? QString::fromStdString(*error.message) : QString{});
      } else {
        addError(item, 0, {});
      }
    }
    if (needsManaged && (mismatchedAdmission || observationFailed)) {
      return failure(QStringLiteral("A selected torrent's current observation is unavailable."));
    }
    if (wantsManagedProgress && mismatchedAdmission) {
      return failure(QStringLiteral("The selected torrent's current progress observation is unavailable."));
    }
    using Phase = engine::ManagedPhase;
    const bool livePeerManager = observed && !observationFailed && !observed->manuallyPaused &&
        (observed->phase == Phase::Downloading || observed->phase == Phase::Seeding);
    if (requested->stalled) {
      if (mismatchedAdmission || (livePeerManager && !observed->stalled)) {
        return failure(QStringLiteral("The selected torrent's stalled state is unavailable."));
      }
      item.insert(stalledName, livePeerManager && *observed->stalled);
    }
    if (requested->recheckProgress) {
      const auto ppm = observed && observed->phase == engine::ManagedPhase::Checking ?
          observed->checkingProgressPpm : std::nullopt;
      // With no disk manager doing an actual check, the original returns 1.
      // During a check it reports the disk manager's integer thousandths.
      item.insert(recheckName, ppm ? (*ppm / 1000) / 1000.0 : 1.0);
    }
    if (requested->eta) {
      qint64 eta = -1; // TR_ETA_NOT_AVAIL
      if (observed && !observed->failure && observed->phase == engine::ManagedPhase::Downloading) {
        const auto& statistics = observed->queueTargetStatistics;
        if (statistics && statistics->admission == observed->admission && statistics->etaSeconds) {
          // Match xmwebui's cutoff, which differs from Java's peer-manager sentinel.
          eta = *statistics->etaSeconds >= 315360000000LL ? -2 : *statistics->etaSeconds;
        }
      }
      item.insert(QStringLiteral("eta"), eta);
    }
    if (requested->seedRatioMode) { item.insert(ratioModeName, 0); }
    if (requested->seedRatioLimit) {
      if (sessionSeedRatio.isUndefined()) {
        const auto config = storage::ConfigFile::load(lease_, "biglybt.config", storage::ApplicationSettingsLimits);
        if (!config || config->recoverySource() != storage::RecoverySource::Primary) {
          return failure(QStringLiteral("The original session settings are unavailable."));
        }
        sessionSeedRatio = originalSeedRatio(config->document());
      }
      item.insert(ratioLimitName, sessionSeedRatio);
    }
    if (wantsPeers) {
      if (mismatchedAdmission || observationFailed) {
        return failure(QStringLiteral("The selected torrent's peer counts are unavailable."));
      }
      addPeerCounts(item, requested->peerCounts, call.jsonrpc2,
          livePeerManager ? observed->connectedPeers : 0, livePeerManager ? observed->connectedSeeds : -1);
      if (wantsPeerActivity) {
        std::optional<engine::PeerTransferActivity> activity{engine::PeerTransferActivity{}};
        if (livePeerManager) {
          activity = peerActivity_ ? peerActivity_(observed->hash, observed->admission, remainingPeerConnections) : std::nullopt;
        }
        if (!activity) { return failure(QStringLiteral("The selected torrent's peer transfer activity is unavailable.")); }
        addPeerActivity(item, requested->peerActivity, call.jsonrpc2, *activity);
      }
    }
    if (wantsActivity) {
      if (mismatchedAdmission) { return failure(QStringLiteral("The selected torrent's last payload activity is unavailable.")); }
      qint64 activity = 0, relative = 0;
      std::optional<engine::RpcPayloadActivity> sample;
      auto stopped = observed ? observed->rpcLatestStopMillis : std::nullopt;
      if (livePeerManager) {
        sample = torrentActivity_ ? torrentActivity_(observed->hash, observed->admission) : std::nullopt;
        if (!sample) { return failure(QStringLiteral("The selected torrent's last payload activity is unavailable.")); }
        if (sample->paused) { stopped = sample->lastCompletedStop; }
      }
      if (sample && !sample->paused) {
        const auto received = sample->receivedIdle;
        const auto sent = sample->sentIdle;
        // The original method treats a zero-second download differently from
        // a missing download timestamp or two positive idle ages.
        const qint64 elapsed = received > 0 && sent > 0 ? std::min(received, sent) : received < 0 ? sent : received;
        activity = sample->sampledWallMillis / 1000 - elapsed;
        relative = -elapsed;
      } else if (stopped) {
        activity = relative = *stopped / 1000;
      } else {
        const auto saved = persistedInactiveActivity_.constFind(torrent.hash);
        if (saved == persistedInactiveActivity_.cend()) {
          return failure(QStringLiteral("The selected torrent's saved activity date is unavailable."));
        }
        activity = relative = *saved / 1000;
      }
      if (requested->activity) { item.insert(activityName, activity); }
      if (requested->activityRelative) { item.insert(relativeActivityName, relative); }
    }
    if (requested->peers) {
      if (mismatchedAdmission || observationFailed) {
        return failure(QStringLiteral("The selected torrent's peer details are unavailable."));
      }
      QJsonArray peers;
      if (livePeerManager) {
        const auto currentPeers = torrentPeers_ ? torrentPeers_(observed->hash, observed->admission,
            remainingPeerRows, remainingPeerVisits, peerFields->contains(QStringLiteral("cc"))) : std::nullopt;
        if (!currentPeers || currentPeers->size() > remainingPeerRows) {
          return failure(QStringLiteral("The selected torrent's peer details are unavailable or exceed the reply bound."));
        }
        for (const auto& peer : *currentPeers) {
          auto row = peerDetailRow(peer, *peerFields, call.jsonrpc2);
          const auto bytes = QJsonDocument(row).toJson(QJsonDocument::Compact).size() + 1;
          if (bytes > remainingDetailBytes) { return failure(QStringLiteral("The peer list exceeds the RPC reply bound.")); }
          remainingDetailBytes -= bytes;
          peers.push_back(std::move(row));
        }
        remainingPeerRows -= currentPeers->size();
      }
      item.insert(QStringLiteral("peers"), std::move(peers));
    }
    if (requested->force) {
      const auto saved = persistedForce_.constFind(torrent.hash);
      if (!observed && saved == persistedForce_.cend()) {
        return failure(QStringLiteral("A selected torrent's force flag is unavailable."));
      }
      item.insert(forceName, observed ? observed->forceStart : *saved);
    }
    if (requested->position) {
      auto position = torrent.savedPosition;
      if (observed && observed->admission == torrent.providerAdmission &&
          !observed->failure && observed->queuePosition) {
        position = *observed->queuePosition;
      }
      if (!position || *position < 0) {
        return failure(QStringLiteral("A selected torrent's queue position is unavailable."));
      }
      item.insert(positionName, *position);
    }
    if (!requested->transfers.isEmpty()) {
      const auto values = observed ? TransferValues{observed->cumulativeReceived, observed->cumulativeSent,
          observed->downloadRate, observed->uploadRate} : TransferValues{torrent.received, torrent.sent, 0, 0};
      if (!addTransfers(item, values, requested->transfers, call.jsonrpc2)) {
        return failure(QStringLiteral("A selected torrent's transfer totals are unavailable."));
      }
    }
    qint64 discarded = 0;
    qint64 failedBytes = 0;
    if (requested->corrupt) {
      const bool liveTransfer = observed && !observed->recheck &&
          observed->allocationMode == core::TorrentAllocationMode::None;
      if (!torrent.restoredBadPayload || (liveTransfer && (!observed->discardedBytes || !observed->hashFailedBytes))) {
        return failure(QStringLiteral("A selected torrent's corrupt payload count is unavailable."));
      }
      const auto& saved = *torrent.restoredBadPayload;
      discarded = core::sourceQueueSum(saved.discarded, liveTransfer ? *observed->discardedBytes : 0);
      failedBytes = core::sourceQueueSum(saved.hashFailed, liveTransfer ? *observed->hashFailedBytes : 0);
      if (failedBytes == 0) { item.insert(corruptName, discarded); }
      else if (observed) {
        if (observed->originalPieceLength <= 0) {
          return failure(QStringLiteral("A selected torrent's piece length is unavailable."));
        }
        auto failedPieces = failedBytes / observed->originalPieceLength;
        if (failedBytes > 0 && failedPieces == 0) { failedPieces = 1; }
        item.insert(corruptName, static_cast<qint64>(core::sourceQueueSum(discarded, failedPieces)));
        failedBytes = 0;
      }
    }
    if (requested->started) {
      auto started = qint64{0};
      const bool ordinary = observed && observed->allocationMode == core::TorrentAllocationMode::None &&
          !observed->recheck;
      if (ordinary && observed->rpcStartWallMillis) {
        if (*observed->rpcStartWallMillis < 0) {
          return failure(QStringLiteral("A selected torrent's current start time is unavailable."));
        }
        started = *observed->rpcStartWallMillis / 1000;
      } else if (ordinary && !observed->manuallyPaused && (observed->phase == engine::ManagedPhase::Downloading ||
          observed->phase == engine::ManagedPhase::Seeding || observed->phase == engine::ManagedPhase::Stopping)) {
        return failure(QStringLiteral("A selected torrent's current start time is unavailable."));
      }
      item.insert(startedName, started);
    }
    if (requested->added) {
      const auto added = persistedAdded_.constFind(torrent.hash);
      if (added == persistedAdded_.cend()) {
        return failure(QStringLiteral("The selected torrent's saved addition time is unavailable."));
      }
      item.insert(addedName, *added / 1000);
    }
    // A full seed has no missing pieces. Selective completion still has a piece picker.
    const bool sampleDesiredAvailability = requested->desiredAvailable && observed && !observed->manuallyPaused &&
        (observed->phase == engine::ManagedPhase::Downloading ||
            (observed->phase == engine::ManagedPhase::Seeding && !observed->complete));
    if (requested->desiredAvailable && !sampleDesiredAvailability) { item.insert(desiredAvailableName, 0); }
    const auto& filesFilter = filesFor(id);
    auto selectedFiles = *fileListSelection;
    if (requested->files) {
      selectedFiles.index |= !filesFilter.indices.empty() || filesFilter.hashes.has_value();
      if (selectedFiles.defaultFields && !filesFilter.indices.empty()) {
        selectedFiles.stats = {};
        selectedFiles.legacyBytesCompleted = call.jsonrpc2;
      }
    }
    std::optional<bool> restoredComplete;
    const bool needRestoredCompletion = requested->uploadRatio && !observed &&
        torrent.restoredTransfer && torrent.restoredTransfer->pendingSeedCredit;
    if (requested->directory || wantsFileState || sampleDesiredAvailability || wantsLimits || !requested->metadata.isEmpty() ||
        needRestoredCompletion || requested->trackers || requested->files || failedBytes != 0 ||
        (requested->size && savedMetadataDownload)) {
      const auto identity = core::TorrentHash::parse(QByteArray::fromHex(torrent.hash.toLatin1()).toStdString());
      if (observed && (sampleDesiredAvailability || requested->haveValid || (wantsPieceSamples && !savedMetadataDownload))) {
        if (observed->totalPieces <= 0 || observed->totalPieces > remainingProgressPieces) {
          return failure(QStringLiteral("The selected piece census exceeds the RPC progress bound."));
        }
        remainingProgressPieces -= observed->totalPieces;
      }
      const bool wantsFileRows = requested->files || requested->fileStats;
      const engine::CurrentTorrentFileQuery query{
          .progress = wantsProgress && observed,
          .fileStatistics = wantsFileBytes,
          .verifiedWantedPieces = requested->haveValid && observed,
          .rateLimits = wantsLimits,
          .restoredCompletion = needRestoredCompletion,
          .storedTrackers = requested->trackers,
          .fileNames = requested->files && fileListSelection->name,
          .fileRowsLimit = wantsFileRows ? std::optional{remainingFileCensus} : std::nullopt,
          .fileMetadata = wantsFileRows || savedMetadataDownload || wantsProgress || !requested->metadata.isEmpty(),
          .fileWanted = wantsFileWanted || (requested->files && selectedFiles.stats.wanted),
          .metadataFileProgress = requested->haveValid,
          .desiredAvailable = sampleDesiredAvailability};
      const auto currentDetails = identity && metadata_ ? metadata_(*identity, query) : std::nullopt;
      if (!currentDetails) { return failure(QStringLiteral("The selected torrent's current metadata is unavailable.")); }
      const auto* details = &currentDetails->details;
      if (wantsFileRows || needRestoredCompletion) {
        if (details->entries.size() > remainingFileCensus) {
          return failure(QStringLiteral("The selected file census exceeds the RPC limit."));
        }
        remainingFileCensus -= details->entries.size();
      }
      if (failedBytes != 0) {
        if (details->pieceLength <= 0) { return failure(QStringLiteral("A selected torrent's piece size is unavailable.")); }
        // Java xmwebui adds discarded bytes to the number of failed pieces.
        auto failedPieces = failedBytes / details->pieceLength;
        if (failedBytes > 0 && failedPieces == 0) { failedPieces = 1; }
        item.insert(corruptName, static_cast<qint64>(core::sourceQueueSum(discarded, failedPieces)));
      }
      if (requested->trackers) {
        if (currentDetails->admission != torrent.providerAdmission || !details->storedTrackers || !details->trackerTerminals) {
          return failure(QStringLiteral("The selected torrent's tracker metadata is unavailable."));
        }
        const auto trackers = trackerRows(*details->storedTrackers, *details->trackerTerminals,
            details->storedTrackerSetsComplete, details->trackerHelperActive, remainingTrackerBytes);
        if (!trackers) { return failure(QStringLiteral("The selected tracker list exceeds the RPC reply bound.")); }
        item.insert(QStringLiteral("trackers"), *trackers);
      }
      if (needRestoredCompletion) { restoredComplete = details->restoredCompletion; }
      if ((wantsFileState || sampleDesiredAvailability || wantsLimits || requested->files) && currentDetails->admission != torrent.providerAdmission) {
        return failure(QStringLiteral("The selected torrent's current file observation is unavailable."));
      }
      if (sampleDesiredAvailability) {
        const auto available = currentDetails->desiredAvailableBytes;
        if (!available) { return failure(QStringLiteral("The selected torrent's available wanted pieces are unavailable.")); }
        item.insert(desiredAvailableName, static_cast<qint64>(*available));
      }
      if (wantsLimits) {
        if (!details->rateLimits) {
          return failure(QStringLiteral("The selected torrent's current rate limits are unavailable."));
        }
        addRateLimits(item, *details->rateLimits, requested->rateLimits, call.jsonrpc2);
      }
      if (requested->fileStats && details->metadataDownload) {
        item.insert(fileStatsName, 0);
      } else if (requested->fileStats) {
        const auto count = details->entries.size();
        if (count > remainingFileRows ||
            (fileFields->downloaded && (!details->fileStatistics || details->fileStatistics->size() != count)) ||
            (fileFields->wanted && (!details->rpcFileWanted || details->rpcFileWanted->size() != count))) {
          return failure(QStringLiteral("The selected file statistics are unavailable or exceed the reply bound."));
        }
        remainingFileRows -= count;
        QJsonArray values;
        for (std::size_t index = 0; index < count; ++index) {
          const engine::TorrentFileStatistics statistics{
              fileFields->downloaded ? details->fileStatistics->at(index).downloaded : 0,
              fileFields->wanted && details->rpcFileWanted->at(index), details->entries[index].priority};
          values.push_back(fileStatsRow(statistics, *fileFields, call.jsonrpc2));
        }
        item.insert(fileStatsName, std::move(values));
      }
      if (requested->files && details->metadataDownload) {
        item.insert(QStringLiteral("files"), QJsonArray{});
      } else if (requested->files) {
        const auto count = details->entries.size();
        if ((selectedFiles.name && (!details->rpcFileNames || details->rpcFileNames->size() != count)) ||
            (selectedFiles.stats.downloaded && (!details->fileStatistics || details->fileStatistics->size() != count)) ||
            (selectedFiles.stats.wanted && (!details->rpcFileWanted || details->rpcFileWanted->size() != count))) {
          return failure(QStringLiteral("The selected file list is unavailable."));
        }
        QJsonArray files;
        const auto selections = filesFilter.size(count);
        if (!countFileSelections(selections)) { return failure(QStringLiteral("The selected file indices exceed the RPC limit.")); }
        for (std::size_t offset = 0; offset < selections; ++offset) {
          const auto index = filesFilter.index(offset);
          if (index < 0 || static_cast<std::size_t>(index) >= count) { continue; }
          const auto& file = details->entries[static_cast<std::size_t>(index)];
          const engine::TorrentFileStatistics statistics{
              selectedFiles.stats.downloaded ? details->fileStatistics->at(index).downloaded : 0,
              selectedFiles.stats.wanted && details->rpcFileWanted->at(index), file.priority};
          const std::string_view name = selectedFiles.name ? std::string_view(details->rpcFileNames->at(index)) : std::string_view{};
          if (name.size() > remainingFileNameBytes) {
            return failure(QStringLiteral("The selected file names exceed the RPC inspection limit."));
          }
          remainingFileNameBytes -= name.size();
          const auto display = name.empty() ? QString{} : QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
          if ((selectedFiles.stats.downloaded && (statistics.downloaded < 0 || statistics.downloaded > file.bytes)) ||
              !appendFileRow(files, fileListRow(statistics, file.bytes, display, index,
                  selectedFiles, call.jsonrpc2), filesFilter, offset, fileTables ? &item : nullptr)) {
            return failure(QStringLiteral("The selected file list is unavailable or exceeds the RPC reply bound."));
          }
        }
        item.insert(QStringLiteral("files"), std::move(files));
      }
      const bool savedValid = requested->haveValid && !currentDetails->admission;
      if (requested->haveValid && currentDetails->admission) {
        if (!currentDetails->verifiedWantedBytes) {
          return failure(QStringLiteral("The selected torrent's verified piece bytes are unavailable."));
        }
        item.insert(haveValidName, static_cast<qint64>(*currentDetails->verifiedWantedBytes));
      }
      if (details->metadataDownload) {
        if (requested->size) {
          item.insert(call.jsonrpc2 ? QStringLiteral("total_size") : QStringLiteral("totalSize"),
              static_cast<qint64>(details->metadataSize));
        }
        if (requested->selectedSize) { item.insert(selectedSizeName, static_cast<qint64>(details->metadataSize)); }
        if (requested->selectedRemaining) {
          item.insert(selectedRemainingName, static_cast<qint64>(details->metadataSize > 0
              ? details->metadataSize - details->metadataDownloaded : -1));
        }
        if (requested->selectedPercent) { item.insert(selectedPercentName, 0.0); }
      }
      if ((wantsProgress && !details->metadataDownload) || savedValid) {
        std::optional<qint64> selectedSize, remaining;
        if (currentDetails->progress) {
          selectedSize = currentDetails->progress->size;
          remaining = currentDetails->progress->remaining;
        } else if (!currentDetails->admission) {
          if (torrent.savedSelected) {
            selectedSize = torrent.savedSelected->bytes;
            remaining = torrent.savedSelected->remaining;
          }
          const bool allWanted = std::ranges::none_of(details->entries, &engine::TorrentFileDetails::skipped);
          if (!selectedSize) {
            selectedSize = 0;
            for (const auto& file : details->entries) {
              if (!file.skipped) { *selectedSize += file.bytes; }
            }
          }
          if (!remaining && *selectedSize == 0) { remaining = 0; }
          if (!remaining && allWanted && torrent.completed && *torrent.completed <= *selectedSize) {
            remaining = *selectedSize - *torrent.completed;
          }
        }
        if (!selectedSize || ((requested->selectedRemaining || requested->selectedPercent || savedValid) && !remaining)) {
          return failure(QStringLiteral("The selected torrent's exact wanted-file progress is unavailable."));
        }
        if (savedValid) { item.insert(haveValidName, std::max<qint64>(0, *selectedSize - *remaining)); }
        if (requested->selectedSize && !details->metadataDownload) { item.insert(selectedSizeName, *selectedSize); }
        if (requested->selectedRemaining && !details->metadataDownload) { item.insert(selectedRemainingName, *remaining); }
        if (requested->selectedPercent && !details->metadataDownload) {
          const auto percent = core::selectedProgressThousandths(*selectedSize, *remaining);
          if (!percent) { return failure(QStringLiteral("The selected torrent's current progress is invalid.")); }
          item.insert(selectedPercentName, *percent / 1000.0);
        }
      }
      if (requested->directory) {
        if (!torrent.savePath.startsWith(u'/')) {
          return failure(QStringLiteral("The selected torrent's original save path is unavailable."));
        }
        const auto directory = details->originalMultifile ? torrent.savePath : QFileInfo(torrent.savePath).path();
        item.insert(directoryName, directory);
      }
      addMetadata(item, {QString::fromStdString(details->comment), QString::fromStdString(details->creator),
          static_cast<qint64>(details->created), details->metadataDownload ? 0 : details->files,
          details->privateTorrent, details->pieces, details->pieceLength,
          details->metadataDownload ? (details->metadataSize > 0
              ? static_cast<float>(details->metadataDownloaded) / static_cast<float>(details->metadataSize) : 0.0f)
              : 1.0f}, requested->metadata, call.jsonrpc2);
    }
    if (requested->uploadRatio) {
      const auto ratio = shareRatio(torrent, observed, restoredComplete);
      if (!ratio) { return failure(QStringLiteral("The selected torrent's share ratio is unavailable.")); }
      item.insert(ratioName, *ratio > 0 ? *ratio / 1000.0 : *ratio);
    }
    rows.emplace_back(id, std::move(item));
  }
  for (const auto& identity : archived_) {
    const auto hash = QString::fromStdString(identity.hash->hex());
    const auto id = identity.id.value_or(0);
    if (!selected->matches(hash, id)) { continue; }
    if (id <= 0) { return failure(QStringLiteral("A selected torrent needs a unique current RPC ID.")); }
    if (rows.size() == 256) { return failure(QStringLiteral("The selected RPC inventory exceeds its torrent limit.")); }
    const auto& archive = *identity.archive;
    const auto name = archive.name ? QJsonValue(QString::fromStdString(*archive.name)) :
        QJsonValue(table ? QJsonValue::Null : QJsonValue::Undefined);
    auto item = torrentFields(*requested, call.jsonrpc2, id, hash, name, archive.size);
    if (requested->trackers) {
      QJsonArray trackers;
      const auto name = archive.tracker ? QJsonValue(QString::fromStdString(*archive.tracker)) : QJsonValue(QJsonValue::Null);
      if (call.jsonrpc2 && !appendTracker(trackers, name, remainingTrackerBytes)) {
        return failure(QStringLiteral("The selected tracker list exceeds the RPC reply bound."));
      }
      item.insert(QStringLiteral("trackers"), trackers);
    }
    if (requested->status) { addTorrentStatus(item, stoppedStatus); }
    if (wantsErrors) { addError(item, 0, {}); }
    if (requested->position) { item.insert(positionName, 0); }
    if (requested->selectedSize) { item.insert(selectedSizeName, static_cast<qint64>(archive.size)); }
    if (requested->selectedRemaining) { item.insert(selectedRemainingName, 0); }
    if (requested->selectedPercent) { item.insert(selectedPercentName, 1.0); }
    if (requested->haveValid) { item.insert(haveValidName, static_cast<qint64>(archive.size)); }
    if (requested->desiredAvailable) { item.insert(desiredAvailableName, 0); }
    if (requested->haveUnchecked) { item.insert(haveUncheckedName, 0); }
    if (requested->finished) { item.insert(finishedName, true); }
    if (requested->uploadRatio) { item.insert(ratioName, 0.0); }
    if (requested->corrupt) { item.insert(corruptName, 0); }
    if (requested->started) { item.insert(startedName, 0); }
    if (requested->activity) { item.insert(activityName, 0); }
    if (requested->activityRelative) { item.insert(relativeActivityName, 0); }
    if (requested->eta) { item.insert(QStringLiteral("eta"), -1); }
    if (requested->stalled) { item.insert(stalledName, false); }
    if (requested->recheckProgress) { item.insert(recheckName, 0.0); }
    if (requested->seedRatioMode) { item.insert(ratioModeName, 0); }
    if (requested->seedRatioLimit) { item.insert(ratioLimitName, 1.0); }
    if (wantsPeers) { addPeerCounts(item, requested->peerCounts, call.jsonrpc2, 0, 0); }
    if (requested->peers) { item.insert(QStringLiteral("peers"), QJsonArray{}); }
    if (wantsPeerActivity) { addPeerActivity(item, requested->peerActivity, call.jsonrpc2, {}); }
    if (requested->fileStats) {
      if (!archive.fileLengths || archive.fileLengths->size() > remainingFileRows) {
        return failure(QStringLiteral("The selected archived file statistics are unavailable or exceed the reply bound."));
      }
      remainingFileRows -= archive.fileLengths->size();
      QJsonArray values;
      for (const auto length : *archive.fileLengths) {
        values.push_back(fileStatsRow({std::max<std::int64_t>(length, 0), length >= 0, 0}, {}, call.jsonrpc2));
      }
      item.insert(fileStatsName, std::move(values));
    }
    if (requested->files) {
      const auto& filter = filesFor(id);
      if (archive.files > remainingFileCensus) {
        return failure(QStringLiteral("The selected archived file census exceeds the RPC limit."));
      }
      remainingFileCensus -= archive.files;
      if (!archive.fileLengths || archive.fileEntries.size() != archive.files) {
        return failure(QStringLiteral("The selected archived file list is unavailable or exceeds the RPC reply bound."));
      }
      auto selection = *fileListSelection;
      selection.index = true;
      selection.legacyBytesCompleted = false;
      if (selection.defaultFields && !filter.indices.empty()) { selection.stats = {}; }
      const auto count = archive.fileEntries.size();
      QJsonArray files;
      const auto selections = filter.size(count);
      if (!countFileSelections(selections)) { return failure(QStringLiteral("The selected file indices exceed the RPC limit.")); }
      for (std::size_t offset = 0; offset < selections; ++offset) {
        const auto index = filter.index(offset);
        if (index < 0 || static_cast<std::size_t>(index) >= count) { continue; }
        const auto& entry = archive.fileEntries[static_cast<std::size_t>(index)];
        if (!entry.length || *entry.length == std::numeric_limits<std::int64_t>::min() || (selection.name && !entry.path)) {
          return failure(QStringLiteral("The selected archived file list is unavailable."));
        }
        QString name;
        if (selection.name) {
#ifdef _WIN32
          constexpr std::string_view separators = "/\\";
#else
          constexpr std::string_view separators = "/";
#endif
          const auto path = std::string_view(*entry.path);
          if (path.size() > remainingFileNameBytes) {
            return failure(QStringLiteral("The selected archived file names exceed the RPC inspection limit."));
          }
          remainingFileNameBytes -= path.size();
          const auto separator = path.find_last_of(separators);
          const auto leaf = separator == path.npos ? path : path.substr(separator + 1);
          name = QString::fromUtf8(leaf.data(), static_cast<qsizetype>(leaf.size()));
        }
        const auto length = *entry.length;
        const auto statistics = engine::TorrentFileStatistics{std::max<std::int64_t>(length, 0), length >= 0, 0};
        const auto bytes = length < 0 ? -length : length;
        const auto row = fileListRow(statistics, bytes, name, index, selection, call.jsonrpc2);
        if (!filter.indices.empty()) {
          // xmwebui inserts the legacy row for an explicit archived index before hash suppression.
          auto leading = call.jsonrpc2 ? fileListRow(statistics, bytes, name, index, selection, false) : row;
          if (call.jsonrpc2 || filter.unchanged(offset, row)) { leading.remove(QStringLiteral("hc")); }
          if (!appendFileValue(files, std::move(leading))) {
            return failure(QStringLiteral("The selected archived file list exceeds the RPC reply bound."));
          }
        }
        if (!appendFileRow(files, row, filter, offset)) {
          return failure(QStringLiteral("The selected archived file list exceeds the RPC reply bound."));
        }
      }
      item.insert(QStringLiteral("files"), std::move(files));
    }
    if (requested->force && table) { item.insert(forceName, QJsonValue::Null); }
    if (requested->added) {
      item.insert(addedName, static_cast<qint64>(identity.addedMillis.value_or(0) / 1000));
    }
    if (requested->directory && (archive.savePath || table)) {
      item.insert(directoryName, archive.savePath ? QJsonValue(QString::fromStdString(*archive.savePath)) :
          QJsonValue(QJsonValue::Null));
    }
    if (!requested->transfers.isEmpty()) { addTransfers(item, {0, 0, 0, 0}, requested->transfers, call.jsonrpc2); }
    if (wantsLimits) { addRateLimits(item, {0, 0}, requested->rateLimits, call.jsonrpc2); }
    addMetadata(item, {QStringLiteral("Download Archived"), QStringLiteral(""), 0, static_cast<qint64>(archive.files),
        false, 1, static_cast<qint64>(archive.size == 0 ? 1 : archive.size), 1.0}, requested->metadata, call.jsonrpc2);
    rows.emplace_back(id, std::move(item));
  }
  QMap<qint64, QJsonObject> observed;
  if (recent) {
    // The loopback listener issues a single session token. Ordinary reads
    // leave that session's last observed rows untouched.
    std::erase_if(rows, [&](const auto& entry) {
      const auto& [id, row] = entry;
      observed.insert(id, row);
      const auto previous = recentRows_.constFind(id);
      return previous != recentRows_.cend() && *previous == row;
    });
  }
  QJsonArray torrents;
  if (table && !rows.empty()) {
    auto keys = rows.front().second.keys();
    if (requested->files && fileTables && !keys.contains(fileKeysName) &&
        std::ranges::any_of(rows, [&](const auto& row) { return row.second.contains(fileKeysName); })) {
      keys.insert(std::lower_bound(keys.begin(), keys.end(), fileKeysName), fileKeysName);
    }
    if (requested->status) { keys.move(keys.indexOf(QStringLiteral("status.biglybt")), keys.indexOf(QStringLiteral("status"))); }
    torrents.push_back(QJsonArray::fromStringList(keys));
    for (const auto& entry : rows) {
      QJsonArray row;
      for (const auto& key : keys) { row.push_back(entry.second.value(key)); }
      torrents.push_back(row);
    }
  } else {
    for (const auto& entry : rows) { torrents.push_back(entry.second); }
  }
  QJsonObject result{{QStringLiteral("torrents"), torrents}};
  if (recent && pendingRemovalCount_) {
    QJsonArray removed;
    for (std::size_t i = 0; i < pendingRemovalCount_; ++i) { removed.push_back(pendingRemovals_[i].id); }
    result.insert(QStringLiteral("removed"), removed);
  }
  if ((recent || requested->files || requested->peers) && call.resultByteBudget &&
      QJsonDocument(result).toJson(QJsonDocument::Compact).size() > *call.resultByteBudget) {
    return failure(QStringLiteral("The changed rows exceed the RPC reply bound."));
  }
  if (recent) {
    auto reply = std::make_shared<char>();
    pendingRecentReply_ = reply;
    auto commit = [this, rows = std::move(observed), reply = std::move(reply),
                   acknowledgedRemoval = removalSequence_]() mutable noexcept {
      recentRows_.swap(rows);
      const auto end = pendingRemovals_.begin() + pendingRemovalCount_;
      const auto retained = std::ranges::find_if(std::ranges::subrange(pendingRemovals_.begin(), end),
          [&](const auto& removal) { return removal.sequence > acknowledgedRemoval; });
      std::shift_left(pendingRemovals_.begin(), end, retained - pendingRemovals_.begin());
      pendingRemovalCount_ = static_cast<std::size_t>(end - retained);
      reply.reset();
    };
    if (call.replyCommit) { *call.replyCommit = std::move(commit); }
    else { commit(); }
  }
  return result;
}

} // namespace biglybtc::app
