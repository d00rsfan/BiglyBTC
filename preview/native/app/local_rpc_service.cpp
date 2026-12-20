// SPDX-License-Identifier: GPL-2.0-or-later
#include "local_rpc_service.hpp"
#include "local_tunnel.hpp"
#include "biglybtc/queue_observations.hpp"
#include "biglybtc/saved_dnd.hpp"
#include "biglybtc/saved_categories.hpp"
#include "biglybtc/saved_download_tag_edits.hpp"

#include "application_settings.hpp"
#include "manual_tag_policy.hpp"
#include "network_policy.hpp"
#include "original_tag_names.hpp"
#include "subscription_download_values.hpp"
#include "subscription_store_internal.hpp"
#include "subscription_values.hpp"
#include "torrent_state.hpp"
#include <biglybtc/queue_policy.hpp>

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <QStorageInfo>
#include <QUrl>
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
QString localRpcResultAge(qint64 elapsedMillis) {
  constexpr std::array units{
      std::pair{31536000000LL, u" yr"}, std::pair{2678400000LL, u" mo"},
      std::pair{604800000LL, u" wk"}, std::pair{86400000LL, u" day"}, std::pair{3600000LL, u" hr"}};
  for (const auto& [unit, suffix] : units) {
    if (elapsedMillis > unit) { return QString::number(elapsedMillis / unit) + QStringView(suffix); }
  }
  return QStringLiteral("< 1 h");
}
QString localRpcResultSize(QStringView formatted) {
  QString display;
  int digits = 0;
  for (const auto character : formatted) {
    if (character.isDigit()) {
      if (++digits <= 3) { display += character; }
    } else if (character != u'.' || digits < 3) { display += character; }
  }
  return display;
}

namespace {
namespace rpc = plugins::rpc;
constexpr char startStopped[] = "Default Start Torrents Stopped";
constexpr char autoPauseStopped[] = "Default Start Torrents Stopped Auto Pause";

std::unexpected<rpc::Failure> permission() {
  return std::unexpected(rpc::Failure{rpc::Failure::Kind::Permission, {}, {}});
}

std::unexpected<rpc::Failure> failure(QString message) {
  return std::unexpected(rpc::Failure{rpc::Failure::Kind::Textual, std::move(message), {}});
}

std::optional<QSet<QString>> optionalFieldList(QJsonValue value) {
  if (value.isUndefined() || value.isNull()) { return QSet<QString>{}; }
  if (!value.isArray() || value.toArray().size() > 64) { return {}; }
  QSet<QString> fields;
  for (const auto& field : value.toArray()) {
    if (!field.isString()) { return {}; }
    fields.insert(field.toString());
  }
  return fields;
}

struct SubscriptionCatalog {
  search::SubscriptionIndex index;
  std::uint64_t revision;
};

std::optional<SubscriptionCatalog> subscriptionCatalog(const storage::ProfileLease& lease) {
  const auto access = lease.sourceAccess();
  if (!access || !access->observationsAllowed()) { return {}; }
  const auto source = storage::ConfigFile::load(lease, "subscriptions.config");
  if (!source) {
    if (source.error().code == storage::ErrorCode::Missing) { return SubscriptionCatalog{{}, access->revision()}; }
    return {};
  }
  auto catalog = search::parseSubscriptionIndex(source->document().originalBytes());
  if (!catalog) { return {}; }
  return SubscriptionCatalog{std::move(*catalog), access->revision()};
}

QString catalogSubscriptionId(const search::SubscriptionSavedRow& row) {
  if (!row.selected.version || row.issue == search::SubscriptionValueError::Ambiguous ||
      row.issue == search::SubscriptionValueError::Malformed) { return {}; }
  return search::subscriptionId(row.selected.shortId);
}

QJsonObject subscriptionResult(const search::SubscriptionResultValue& stored, const QSet<QString>& fields, qint64 now) {
  auto result = QJsonDocument::fromJson(QByteArray::fromStdString(stored.json)).object();
  result.insert(QStringLiteral("subs_is_read"), stored.read);
  result.insert(QStringLiteral("subs_id"), search::subscriptionId(stored.key));
  bool valid = false;
  const auto stamp = result.value(QStringLiteral("ts")).toString().toLongLong(&valid);
  if (valid && stamp > 0) { result.insert(QStringLiteral("d"), localRpcResultAge(now - stamp)); }
  if (const auto length = result.value(QStringLiteral("l")); length.isString()) {
    result.insert(QStringLiteral("l"), localRpcResultSize(length.toString()));
  }
  if (fields.isEmpty()) { return result; }
  QJsonObject filtered;
  for (const auto& name : fields) {
    const auto value = result.value(name);
    if (!value.isUndefined()) { filtered.insert(name, value); }
  }
  return filtered;
}

QJsonObject freeSpace(const rpc::Call& call) {
  const auto requested = call.arguments.value(QStringLiteral("path"));
  if (!requested.isString()) { return {}; }
  const auto path = requested.toString();
  auto candidate = QDir::fromNativeSeparators(path);
  qint64 available = 0;
  if (candidate.size() <= 32768 && !candidate.contains(QChar::Null)
#ifdef Q_OS_WIN
      && !candidate.startsWith(u"//")
#endif
  ) {
    while (!candidate.isEmpty()) {
      const QFileInfo file(candidate);
      if (file.exists()) {
        const QStorageInfo volume(file.filePath());
        if (volume.isValid() && volume.isReady()) { available = std::max<qint64>(0, volume.bytesAvailable()); }
        break;
      }
      const auto parent = file.path();
      if (parent == candidate || (parent == u"." && !candidate.contains(u'/'))) { break; }
      candidate = parent;
    }
  }
  QJsonObject result{{QStringLiteral("path"), path}, {QStringLiteral("size-bytes"), available}};
  if (call.jsonrpc2) { result.insert(QStringLiteral("size_bytes"), available); }
  return result;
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
  bool trackerStats = false;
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
  bool tagUids = false;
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
    else if (name == (call.jsonrpc2 ? u"tracker_stats" : u"trackerStats")) { selection.trackerStats = true; }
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
    else if (name == u"tag-uids" || (call.jsonrpc2 && name == u"tag_uids")) { selection.tagUids = true; }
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

struct TrackerRowStatistics {
  QString host;
  QString result;
  int state = 0;
  std::int64_t peers = -1;
  int seeders = -1, leechers = -1, downloaded = -1;
  std::int64_t completedSeconds = 0, nextSeconds = 0;
};

// Optional sources come and go independently of the configured tracker tiers.
enum class TrackerRowId : int { Position, HttpSeeds = 256, AzureusDht, MainlineDht, Incoming, Pex, PeerCache, Lan };
static_assert(core::MaximumIntakeTrackerTiers + 1 < static_cast<std::size_t>(TrackerRowId::HttpSeeds));

bool appendTracker(QJsonArray& rows, const QJsonValue& name, std::size_t& remainingBytes,
    const TrackerRowStatistics* stats = nullptr, bool jsonrpc2 = false,
    TrackerRowId source = TrackerRowId::Position) {
  const int id = source == TrackerRowId::Position ? static_cast<int>(rows.size()) + 1 : static_cast<int>(source);
  QJsonObject row{{QStringLiteral("id"), id},
      {QStringLiteral("announce"), name}, {QStringLiteral("scrape"), name}, {QStringLiteral("tier"), 0}};
  if (stats) {
    const auto add = [&](const char16_t* legacy, const char16_t* current, QJsonValue value) {
      row.insert(QString::fromUtf16(jsonrpc2 ? current : legacy), std::move(value));
    };
    row.insert(QStringLiteral("host"), stats->host);
    add(u"announceState", u"announce_state", stats->state);
    add(u"scrapeState", u"scrape_state", stats->state);
    add(u"downloadCount", u"download_count", stats->downloaded);
    add(u"seederCount", u"seeder_count", stats->seeders);
    add(u"leecherCount", u"leecher_count", stats->leechers);
    add(u"hasAnnounced", u"has_announced", true);
    add(u"hasScraped", u"has_scraped", false);
    add(u"isBackup", u"is_backup", false);
    add(u"lastAnnouncePeerCount", u"last_announce_peer_count", static_cast<qint64>(stats->peers));
    add(u"lastAnnounceResult", u"last_announce_result", stats->result);
    add(u"lastScrapeResult", u"last_scrape_result", stats->result);
    add(u"lastAnnounceStartTime", u"last_announce_start_time", 0);
    add(u"lastScrapeStartTime", u"last_scrape_start_time", 0);
    add(u"lastAnnounceSucceeded", u"last_announce_succeeded", stats->peers >= 0);
    add(u"lastScrapeSucceeded", u"last_scrape_succeeded", stats->peers >= 0);
    add(u"lastAnnounceTimedOut", u"last_announce_timed_out", false);
    add(u"lastScrapeTimedOut", u"last_scrape_timed_out", false);
    add(u"lastAnnounceTime", u"last_announce_time", static_cast<qint64>(stats->completedSeconds));
    add(u"lastScrapeTime", u"last_scrape_time", 0);
    add(u"nextAnnounceTime", u"next_announce_time", static_cast<qint64>(stats->nextSeconds));
    add(u"nextScrapeTime", u"next_scrape_time", 0);
  }
  const auto cost = static_cast<std::size_t>(QJsonDocument(row).toJson(QJsonDocument::Compact).size()) + 1;
  if (cost > remainingBytes) { return false; }
  remainingBytes -= cost;
  rows.append(std::move(row));
  return true;
}

std::optional<QJsonArray> trackerRows(const engine::TorrentDetails& details,
    std::size_t& remainingBytes, bool stats = false, bool jsonrpc2 = false) {
  const auto& fields = *details.storedTrackers;
  const auto& terminals = *details.trackerTerminals;
  QJsonArray rows;
  const auto primary = QString::fromStdString(fields.announce);
  bool primaryInList = false;
  const auto append = [&](const auto& group) {
    auto newest = std::int64_t{0};
    auto name = group.front();
    std::optional<engine::RpcTrackerScrape> stopped;
    for (const auto& url : group) {
      const auto runtimeUrl = engine::existingTrackerRuntimeUrl(url);
      const auto result = terminals.find(runtimeUrl);
      if (result != terminals.end() && result->second.completedNanos > newest) {
        newest = result->second.completedNanos;
        name = url;
      }
      if (stats) {
        const auto found = details.stoppedTrackerScrapes.find(runtimeUrl);
        if (found != details.stoppedTrackerScrapes.end()) {
          const auto& scrape = found->second;
          auto& aggregate = stopped ? *stopped : stopped.emplace();
          aggregate.seeders = std::max(aggregate.seeders, scrape.seeders);
          aggregate.leechers = std::max(aggregate.leechers, scrape.leechers);
          aggregate.downloaded = std::max(aggregate.downloaded, scrape.downloaded);
          aggregate.completedSeconds = std::max(aggregate.completedSeconds, scrape.completedSeconds);
          if (scrape.nextSeconds && (!aggregate.nextSeconds || scrape.nextSeconds < aggregate.nextSeconds)) {
            aggregate.nextSeconds = scrape.nextSeconds;
          }
          // DownloadManagerImpl.getScrape takes the last usable status in
          // declared URL order independently of the per-field maxima.
          aggregate.failed = scrape.failed;
        }
      }
    }
    const auto found = terminals.find(engine::existingTrackerRuntimeUrl(name));
    const auto* sample = found == terminals.end() ? nullptr : &found->second;
    if (details.trackerHelperActive) { name = name.substr(0, name.find('?')); }
    const auto display = QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
    if (display.isEmpty() || display.startsWith(u"dht:", Qt::CaseInsensitive)) { return true; }
    if (display.size() > static_cast<qsizetype>(core::MaximumIntakeTrackerUrlBytes)) { return false; }
    if (!stats) { return appendTracker(rows, display, remainingBytes); }

    TrackerRowStatistics row;
    row.host = QUrl(display).host();
    if (row.host.contains(u':')) { row.host = u'[' + row.host + u']'; }
    if (sample) {
      row.state = 2;
      if (sample->completedNanos) {
        if (!sample->succeeded || sample->completedSeconds <= 0 || !sample->result) { return false; }
        row.state = *sample->succeeded ? 1 : 0;
        row.result = *sample->succeeded ? QStringLiteral("OK") : QString::fromStdString(*sample->result);
        if (row.result.isEmpty()) { row.result = QStringLiteral("Offline"); }
      }
      row.peers = sample->peers;
      row.seeders = sample->seeders;
      row.leechers = sample->leechers;
      row.downloaded = sample->downloaded;
      row.completedSeconds = sample->completedSeconds;
      row.nextSeconds = sample->nextSeconds;
    } else if (stopped && !details.trackerHelperActive) {
      row.result = stopped->failed
          ? QCoreApplication::translate("LocalRpcService", "Scrape Error")
          : QCoreApplication::translate("LocalRpcService", "Scrape OK");
      row.completedSeconds = stopped->completedSeconds;
      row.nextSeconds = stopped->nextSeconds;
    }
    if (stopped) {
      if (row.seeders < 0) { row.seeders = stopped->seeders; }
      if (row.leechers < 0) { row.leechers = stopped->leechers; }
      if (row.downloaded < 0) { row.downloaded = stopped->downloaded; }
    }
    return appendTracker(rows, display, remainingBytes, &row, jsonrpc2);
  };
  for (const auto& group : fields.tiers) {
    if (group.empty()) { continue; }
    primaryInList |= std::ranges::any_of(group, [&](const auto& url) {
      return primary.compare(QString::fromStdString(url), Qt::CaseInsensitive) == 0;
    });
    if (!QString::fromStdString(group.front()).startsWith(u"dht:", Qt::CaseInsensitive) &&
        !append(group)) { return {}; }
  }
  if ((!details.storedTrackerSetsComplete || fields.tiers.empty()) && !primaryInList &&
      !append(std::array{fields.announce})) { return {}; }
  {
    TrackerRowStatistics row;
    row.host = QCoreApplication::translate("LocalRpcService", "Peer cache");
    if (const auto& cache = details.rpcTrackerPeerCache) {
      row.host = QCoreApplication::translate("LocalRpcService", "Peer cache: used=%1").arg(cache->used);
      if (cache->enabled) {
        row.state = 1;
        row.peers = cache->size;
      }
    }
    if (!appendTracker(rows, row.host, remainingBytes, stats ? &row : nullptr, jsonrpc2,
        TrackerRowId::PeerCache)) { return {}; }
  }
  if (const auto& seeds = details.rpcWebSeeds) {
    QStringList names;
    for (const auto& text : seeds->urls) {
      const QUrl url(QString::fromStdString(text), QUrl::StrictMode);
      if (url.isValid() && !url.host().isEmpty() && (url.scheme() == u"http" || url.scheme() == u"https")) {
        names.push_back(url.toString(QUrl::RemoveUserInfo | QUrl::RemoveQuery | QUrl::RemoveFragment));
      }
    }
    TrackerRowStatistics row;
    row.host = QCoreApplication::translate("LocalRpcService", "HTTP Seeds");
    if (seeds->running && !names.isEmpty()) {
      row.state = 1;
      row.seeders = static_cast<int>(names.size());
    }
    if (!appendTracker(rows, names.join(QStringLiteral(", ")), remainingBytes, stats ? &row : nullptr,
        jsonrpc2, TrackerRowId::HttpSeeds)) {
      return {};
    }
  }
  if (const auto& dht = details.rpcAzureusDht) {
    TrackerRowStatistics row;
    row.host = QCoreApplication::translate("LocalRpcService", "DHT");
    row.state = dht->running ? 1 : 0;
    row.seeders = dht->seeders;
    row.leechers = dht->leechers;
    row.peers = dht->peers;
    row.completedSeconds = dht->completedSeconds;
    row.nextSeconds = dht->nextSeconds >= QDateTime::currentSecsSinceEpoch() ? dht->nextSeconds : 0;
    const auto name = QCoreApplication::translate("LocalRpcService", "DHT: Running");
    if (!appendTracker(rows, name, remainingBytes, stats ? &row : nullptr, jsonrpc2, TrackerRowId::AzureusDht)) {
      return {};
    }
  }
  if (const auto& lan = details.rpcLanTracker) {
    TrackerRowStatistics row;
    row.host = QCoreApplication::translate("LocalRpcService", "LAN");
    row.state = lan->running ? 1 : 0;
    row.peers = lan->peers;
    row.seeders = lan->seeders;
    row.leechers = lan->leechers;
    row.nextSeconds = lan->nextSeconds >= QDateTime::currentSecsSinceEpoch() ? lan->nextSeconds : 0;
    if (details.privateTorrent) { row.result = QCoreApplication::translate("LocalRpcService", "Private"); }
    const auto name = QCoreApplication::translate("LocalRpcService", "%1 local clients discovered").arg(lan->instances);
    if (!appendTracker(rows, name, remainingBytes, stats ? &row : nullptr, jsonrpc2, TrackerRowId::Lan)) { return {}; }
  }
  if (const auto& scrape = details.rpcMainlineScrape) {
    TrackerRowStatistics row;
    row.host = QCoreApplication::translate("LocalRpcService", "Plugin");
    row.state = scrape->running ? 1 : 0;
    row.seeders = scrape->seeders;
    row.leechers = scrape->leechers;
    row.peers = scrape->peers;
    row.completedSeconds = scrape->completedSeconds;
    row.nextSeconds = scrape->nextSeconds;
    auto name = QStringLiteral("mlDHT %1/%2").arg(row.seeders).arg(row.leechers);
    if (row.peers >= 0) { name += QStringLiteral("/%1").arg(row.peers); }
    if (!appendTracker(rows, name, remainingBytes, stats ? &row : nullptr, jsonrpc2, TrackerRowId::MainlineDht)) {
      return {};
    }
  }
  {
    const auto& pex = details.rpcPex;
    TrackerRowStatistics row;
    row.host = QCoreApplication::translate("LocalRpcService", "PEX");
    QString name;
    if (pex.running) {
      row.state = pex.enabled ? 1 : 0;
      if (pex.enabled && pex.counts) { row.peers = pex.counts->selected; }
      if (details.privateTorrent) { row.result = QCoreApplication::translate("LocalRpcService", "Private"); }
      const auto count = [&](int engine::RpcPexCounts::* field) {
        return pex.counts ? QString::number((*pex.counts).*field) : QStringLiteral("?");
      };
      name = QCoreApplication::translate("LocalRpcService", "Connected to %1 peers (pending: pex=%2, other=%3)")
          .arg(count(&engine::RpcPexCounts::connected), count(&engine::RpcPexCounts::pending),
              count(&engine::RpcPexCounts::other));
    }
    if (!appendTracker(rows, name, remainingBytes, stats ? &row : nullptr, jsonrpc2, TrackerRowId::Pex)) {
      return {};
    }
  }
  const auto& incoming=details.rpcIncoming;
  TrackerRowStatistics row;
  row.host=QCoreApplication::translate("LocalRpcService", "Incoming");
  row.state=incoming.running || incoming.awaitingActivation ? 1 : 0;
  QString name;
  if (incoming.running) {
    // BiglyBT includes TCP and its legacy UDP protocol here. uTP has its own count.
    row.peers=incoming.tcp.value_or(-1);
    const auto count=[](const auto& value) {
      return value?QString::number(static_cast<qint64>(*value)):QStringLiteral("?");
    };
    name=QCoreApplication::translate("LocalRpcService", "Current: TCP=%1, UDP=%2; Total ever=%3")
        .arg(count(incoming.tcp),count(incoming.utp)+QStringLiteral("/0"),count(incoming.total));
  }
  if (!appendTracker(rows, name, remainingBytes, stats ? &row : nullptr, jsonrpc2, TrackerRowId::Incoming)) {
    return {};
  }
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

std::int32_t javaLongHash(qint64 value) {
  const auto bits = static_cast<std::uint64_t>(value);
  return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(bits ^ (bits >> 32)));
}

using ManualRpcTags = QMap<qint64, const ui::TagChip*>;

ManualRpcTags manualRpcTags(const ui::TagStripPresentation& source) {
  ManualRpcTags rows;
  if (source) {
    for (const auto& chip : source->chips) {
      if (chip.kind == ui::TagChipKind::Manual && chip.tagId) {
        rows.insert((qint64{3} << 32) | *chip.tagId, &chip);
      }
    }
  }
  return rows;
}

const core::Node* manualTagRecord(const core::Document* source, qint32 id) {
  const auto* manual = source ? source->find("3") : nullptr;
  return manual ? manual->find(std::to_string(id)) : nullptr;
}

QJsonObject manualTagConstraint(const core::Node* record) {
  const auto* config = record ? record->find("c") : nullptr;
  const auto* property = config ? config->find("pp.constraint") : nullptr;
  if (!property || property->type != core::Node::Type::List || property->children.empty()) { return {}; }
  const auto& expression = property->children.front();
  if (expression.type != core::Node::Type::Bytes || expression.bytes.empty()) { return {}; }
  const auto* mode = property->children.size() > 1 ? &property->children[1] : nullptr;
  const auto* enabled = config->find("pp.enabled.constraint");
  return {{QStringLiteral("text"), QString::fromUtf8(expression.bytes)},
      {QStringLiteral("mode"), mode && mode->type == core::Node::Type::Bytes ?
          QString::fromUtf8(mode->bytes) : QStringLiteral("am=0;")},
      {QStringLiteral("enabled"), !enabled || enabled->type != core::Node::Type::Integer || enabled->integer == 1}};
}

qint64 manualTagInteger(const core::Node* config, std::string_view key, qint64 fallback) {
  const auto* value = config ? config->find(key) : nullptr;
  return value && value->type == core::Node::Type::Integer ? value->integer : fallback;
}

QJsonObject manualTagFileLocations(const core::Node* config) {
  struct Location {
    std::string_view pathKey, flagsKey;
    QStringView name;
  };
  constexpr std::array locations{
      Location{"fl.init", "fl.init.o", u"initial-save-folder"},
      Location{"fl.comp", "fl.comp.o", u"move-on-complete"},
      Location{"fl.copy", "fl.copy.o", u"copy-on-complete"},
      Location{"fl.rem", "fl.rem.o", u"move-on-remove"}};
  QJsonObject result;
  for (const auto& location : locations) {
    const auto* value = config ? config->find(location.pathKey) : nullptr;
    if (!value || value->type != core::Node::Type::Bytes || value->bytes.find('\0') != std::string_view::npos) { continue; }
    const auto path = QString::fromUtf8(value->bytes);
    const auto absolute = path.isEmpty() ? QDir::currentPath() : QFileInfo(path).absoluteFilePath();
    result.insert(location.name.toString(), QDir::toNativeSeparators(absolute));
    result.insert(location.name.toString() + QStringLiteral("-flags"), manualTagInteger(config, location.flagsKey, 1));
  }
  return result;
}

QJsonObject manualTagLimit(const core::Node* config) {
  const auto value = [&](std::string_view key) {
    return std::bit_cast<qint32>(static_cast<quint32>(manualTagInteger(config, key, 0)));
  };
  const auto maximum = value("max.t");
  if (maximum < 0) { return {}; }
  return {{QStringLiteral("max-taggables"), maximum}, {QStringLiteral("removal-strategy"), value("max.t.r")},
      {QStringLiteral("ordering"), value("max.t.o")}};
}

QJsonObject manualTagRow(const ui::TagChip& chip, qint64 uid, const QSet<QString>& fields,
    const core::Node* record = nullptr, std::optional<bool> publicDefault = {}) {
  const auto colour = chip.colour.value_or(core::ManualTagDefaultRgb);
  QString rgb = QStringLiteral("#");
  for (const auto component : colour) { rgb += QStringLiteral("%1").arg(component, 2, 16, u'0'); }
  QJsonObject row;
  const auto add = [&](QString name, QJsonValue value) {
    if (fields.isEmpty() || fields.contains(name)) { row.insert(std::move(name), std::move(value)); }
  };
  add(QStringLiteral("uid"), uid);
  add(QStringLiteral("id"), *chip.tagId);
  add(QStringLiteral("name"), chip.name);
  add(QStringLiteral("type"), 3);
  add(QStringLiteral("type-name"), ui::originalTagDisplayName(QStringLiteral("tag.type.man")));
  add(QStringLiteral("visible"), chip.visible);
  add(QStringLiteral("color"), rgb);
  add(QStringLiteral("group"), chip.group ? QJsonValue(*chip.group) : QJsonValue(QJsonValue::Null));
  if (chip.membershipKnown) { add(QStringLiteral("count"), chip.hashes.size()); }
  if (fields.isEmpty() || fields.contains(QStringLiteral("constraint"))) {
    const auto constraint = manualTagConstraint(record);
    if (!constraint.isEmpty()) { row.insert(QStringLiteral("constraint"), constraint); }
  }
  const auto* config = record ? record->find("c") : nullptr;
  if (fields.isEmpty() || fields.contains(QStringLiteral("file-location"))) {
    add(QStringLiteral("file-location"), manualTagFileLocations(config));
  }
  if (fields.isEmpty() || fields.contains(QStringLiteral("limit"))) {
    add(QStringLiteral("limit"), manualTagLimit(config));
  }
  if (record && (fields.isEmpty() || fields.contains(QStringLiteral("auto_add")) ||
      fields.contains(QStringLiteral("auto_remove")) || fields.contains(QStringLiteral("canBePublic")) ||
      fields.contains(QStringLiteral("public")))) {
    const auto policy = classifyManualTagMembership(*record);
    if (!policy.malformed) {
      const auto* allowed = config ? config->find("canpub") : nullptr;
      const auto* saved = config ? config->find("pub") : nullptr;
      const bool automatic = policy.autoAdd || policy.autoRemove;
      add(QStringLiteral("auto_add"), policy.autoAdd);
      add(QStringLiteral("auto_remove"), policy.autoRemove);
      add(QStringLiteral("canBePublic"), !automatic &&
          (!allowed || allowed->type != core::Node::Type::Integer || allowed->integer == 1));
      if (automatic) { add(QStringLiteral("public"), false); }
      else if (saved && saved->type == core::Node::Type::Integer) { add(QStringLiteral("public"), saved->integer == 1); }
      else if (publicDefault) { add(QStringLiteral("public"), *publicDefault); }
    }
  }
  return row;
}

rpc::DispatchResult listTags(const rpc::Call& call, const ui::Presentation& source, const core::Document* tagsSource,
    const storage::ProfileLease& lease) {
  if (!source || !source->tagStrip) { return failure(QStringLiteral("Current library tags are unavailable.")); }
  const auto fields = optionalFieldList(call.arguments.value(QStringLiteral("fields")));
  if (!fields) { return failure(QStringLiteral("Tag fields must be a list of strings.")); }
  std::optional<bool> publicDefault;
  if (tagsSource && (fields->isEmpty() || fields->contains(QStringLiteral("public")))) {
    const auto settings = storage::ConfigFile::load(lease, "biglybt.config", storage::ApplicationSettingsLimits);
    if (settings && settings->recoverySource() == storage::RecoverySource::Primary) {
      const auto* flag = settings->document().find("tag.manager.pub.default");
      publicDefault = !flag || flag->type != core::Node::Type::Integer || static_cast<std::uint32_t>(flag->integer) != 0;
    }
  }
  QJsonArray tags;
  std::uint64_t hash = 0;
  auto budget = call.resultByteBudget.value_or(1024 * 1024);
  const auto manual = manualRpcTags(source->tagStrip);
  for (auto tag = manual.cbegin(); tag != manual.cend(); ++tag) {
    auto row = manualTagRow(**tag, tag.key(), *fields, manualTagRecord(tagsSource, *(*tag)->tagId), publicDefault);

    // Match xmwebui's hash for the selected TreeMap fields. Only uid is a Java Long.
    std::uint64_t rowHash = 0;
    for (auto field = row.constBegin(); field != row.constEnd(); ++field) {
      rowHash = rowHash * 31 + static_cast<std::uint64_t>(javaStringHash(field.key()));
      const auto value = field.value();
      std::int32_t code;
      if (value.isString()) { code = javaStringHash(value.toString()); }
      else if (value.isBool()) { code = value.toBool() ? 1231 : 1237; }
      else if (value.isDouble()) { code = javaLongHash(value.toInteger()); }
      else { continue; } // The original LinkedHashMap values are skipped by the Java hash.
      rowHash = rowHash * 31 + static_cast<std::uint64_t>(code);
    }
    hash = hash * 31 + rowHash;
    budget -= QJsonDocument(row).toJson(QJsonDocument::Compact).size() + 1;
    if (budget < 0) { return failure(QStringLiteral("The requested tag list exceeds the RPC reply limit.")); }
    tags.push_back(std::move(row));
  }
  const auto hashCode = QString::number(hash, 16);
  QJsonObject result{{QStringLiteral("tags-hc"), hashCode}};
  if (call.arguments.value(QStringLiteral("tags-hc")) != hashCode) {
    result.insert(QStringLiteral("tags"), tags);
  }
  return result;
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
    else { value = javaLongHash(field.toInteger()); }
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
    StoppedPublishedScrapeFailed stoppedPublishedScrapeFailed, TorrentPeers torrentPeers, TorrentActivity torrentActivity,
    std::filesystem::path profile, quint64 profileSession, SubscriptionEdits subscriptionEdits, EditTag editTag,
    Search search, AddTorrent addTorrent, Lifecycle lifecycle, ManualTagConfig manualTagConfig)
    : lease_(lease), originalPluginDirectory_(std::move(originalPluginDirectory)), profile_(std::move(profile)),
      profileSession_(profileSession), library_(std::move(library)),
      currentStatistics_(std::move(statistics)), cumulativeStatistics_(std::move(cumulative)),
      authorizeWrite_(std::move(authorizeWrite)), metadata_(std::move(metadata)),
      managedDownloads_(std::move(managedDownloads)), peerActivity_(std::move(peerActivity)),
      controlDownloads_(std::move(controlDownloads)),
      recheckDownloads_(std::move(recheckDownloads)), removeDownloads_(std::move(removeDownloads)),
      reannounceDownloads_(std::move(reannounceDownloads)),
      setTorrentRates_(std::move(setTorrentRates)), allocateIdentity_(std::move(allocateIdentity)),
      stoppedPublishedScrapeFailed_(std::move(stoppedPublishedScrapeFailed)), torrentPeers_(std::move(torrentPeers)),
      torrentActivity_(std::move(torrentActivity)), subscriptionEdits_(std::move(subscriptionEdits)),
      editTag_(std::move(editTag)), search_(std::move(search)), addTorrent_(std::move(addTorrent)),
      lifecycle_(std::move(lifecycle)), manualTagConfig_(std::move(manualTagConfig)) {}

LocalRpcService::~LocalRpcService() = default;

bool LocalRpcService::start(quint16 port, rpc::HttpCredentials credentials) {
  return lease_.valid() && library_ && listener_.start(port, std::move(credentials),
      [this](const rpc::Call& call) { return dispatch(call); },
      [this](QByteArrayView method, QByteArrayView target, QByteArrayView body) {
        return pairingRequest(method, target, body);
      });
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
  QJsonArray supported{QStringLiteral("method:tags-get-list"), QStringLiteral("method:subscription-get"),
      QStringLiteral("method:config-get")};
  if (torrentPeers_) { supported.push_back(QStringLiteral("field:torrent-get:peer-fields")); }
  if (managedDownloads_) { supported.push_back(QStringLiteral("field:torrent-get:eta")); }
  if (search_) {
    supported.push_back(QStringLiteral("method:vuze-search-start"));
    supported.push_back(QStringLiteral("method:vuze-search-get-results"));
    supported.push_back(QStringLiteral("method:vuze-search-cancel"));
  }
  if (authorizeWrite_ && authorizeWrite_(*original)) {
    supported.push_back(QStringLiteral("method:config-set"));
    supported.push_back(QStringLiteral("method:config-set:null-resets"));
    if (lifecycle_) { supported.push_back(QStringLiteral("method:vuze-lifecycle")); }
    if (editTag_) {
      supported.push_back(QStringLiteral("method:tags-add"));
      supported.push_back(QStringLiteral("method:tags-set"));
    }
    if (subscriptionEdits_) { supported.push_back(QStringLiteral("method:subscription-set")); }
    if (addTorrent_) { supported.push_back(QStringLiteral("torrent-add:torrent-duplicate")); }
  }
  values.insert(QStringLiteral("rpc-supports"), supported);
  auto version = QCoreApplication::applicationVersion();
  if (version.isEmpty()) { version = QStringLiteral("Source"); }
  if (call.jsonrpc2) {
    // The JSON-RPC 2 dialect uses semantic protocol versioning and a separate app revision.
    values.insert(QStringLiteral("rpc-version-semver"), QStringLiteral("6.0.0"));
    version += QStringLiteral(" (a)");
  } else {
    values.insert(QStringLiteral("rpc-version"), 17);
    values.insert(QStringLiteral("rpc-version-minimum"), 6);
  }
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
  const auto startKey = call.jsonrpc2 ? QStringLiteral("start_added_torrents") : QStringLiteral("start-added-torrents");
  const auto directoryKey = call.jsonrpc2 ? QStringLiteral("download_dir") : QStringLiteral("download-dir");
  const auto start = call.arguments.value(startKey);
  const auto directory = call.arguments.value(directoryKey);
  const auto count = !start.isUndefined() + !directory.isUndefined();
  if (!count || call.arguments.size() != count || (!start.isUndefined() && !start.isBool()) ||
      (!directory.isUndefined() && !directory.isString())) {
    return failure(QStringLiteral("Supply the supported start-added-torrents and download-dir settings."));
  }
  auto& document = file->document();
  bool changed = false;
  if (start.isBool()) {
    const auto prior = originalInteger(document, startStopped, 0);
    if (!prior) { return failure(QStringLiteral("The original start-added-torrents setting is unavailable.")); }
    const bool stopped = !start.toBool();
    if ((*prior != 0) != stopped) {
      if (!document.replaceValue(startStopped, stopped ? "i1e" : "i0e")) {
        return failure(QStringLiteral("The original start-added-torrents setting could not be prepared."));
      }
      changed = true;
    }
  }
  if (directory.isString()) {
    const auto path = directory.toString();
    const auto bytes = path.toUtf8();
    if (bytes.size() > 4096 || bytes.contains('\0') || QString::fromUtf8(bytes) != path ||
        (!path.isEmpty() && !QDir::isAbsolutePath(path))) {
      return failure(QStringLiteral("The download directory must be an absolute path or empty."));
    }
    constexpr std::string_view setting = "Default save path";
    const auto* prior = document.find(setting);
    if (!prior || prior->type != core::Node::Type::Bytes || QByteArrayView(prior->bytes) != bytes) {
      if (!document.replaceValue(setting, std::to_string(bytes.size()) + ':' + bytes.toStdString())) {
        return failure(QStringLiteral("The original download directory could not be prepared."));
      }
      changed = true;
    }
  }
  if (changed && !file->save(lease_)) {
    return failure(QStringLiteral("The original session settings could not be saved."));
  }
  return QJsonObject{};
}

#include "local_rpc_config.inc"

std::expected<void, storage::Error> LocalRpcService::refreshInventory(quint64 revision, bool force) {
  if (!force && revision_ == revision) { return {}; }
  auto saved = storage::readRpcProfileSnapshot(lease_, originalPluginDirectory_);
  if (!saved) { return std::unexpected(saved.error()); }
  if (pendingMagnet_) {
    const auto& pending = pendingMagnet_->receipt;
    if (!saved->nextId || *saved->nextId <= *pending.id || !saved->issues.empty() ||
        std::ranges::any_of(saved->identities, [&](const auto& row) {
          return row.id == *pending.id || !row.hash || QString::fromStdString(row.hash->hex()).startsWith(pending.hash);
        })) {
      return std::unexpected(storage::Error{storage::ErrorCode::Conflict, "Refresh the pending magnet inventory"});
    }
  }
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
  if (pendingMagnet_) {
    const auto& pending = pendingMagnet_->receipt;
    persistedIds_.insert(pending.hash, *pending.id);
  }
  revision_ = revision;
  return {};
}

rpc::DispatchResult LocalRpcService::controlTorrents(const rpc::Call& call, core::DownloadAction action) {
  if (!controlDownloads_) { return permission(); }
  if (call.method == u"torrent-start-all" || call.method == u"torrent-stop-all") {
    if (!authorizedSettings()) { return permission(); }
    const auto current = library_();
    if (!current || !current->revision || current->items.size() > 256) {
      return failure(QStringLiteral("The current local RPC inventory is unavailable."));
    }
    ui::DownloadTargets targets;
    for (const auto& torrent : current->items) {
      if (torrent.actionMask & ui::downloadActionBit(action)) { targets.push_back({torrent.hash, current->revision}); }
    }
    if (!targets.empty()) {
      const auto applied = controlDownloads_(std::move(targets), action, true);
      if (!applied) { return failure(QString::fromStdString(applied.error().message).left(512)); }
    }
    return QJsonObject{};
  }
  QString archivedFailure;
  if (call.method.startsWith(u"queue-move-")) {
    archivedFailure = QStringLiteral("Restore the selected archived torrent before moving it.");
  } else if (action != core::DownloadAction::Stop) {
    archivedFailure = QStringLiteral("Restore the selected archived torrent before starting it.");
  }
  return applyTorrentCommand(call, [this, action](ui::DownloadTargets targets) {
    return controlDownloads_(std::move(targets), action, false);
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

rpc::DispatchResult LocalRpcService::subscriptions(const rpc::Call& call) const {
  const auto fields = optionalFieldList(call.arguments.value(QStringLiteral("fields")));
  if (!fields) { return failure(QStringLiteral("Subscription fields must be a list of strings.")); }
  const auto byTorrent = call.arguments.value(QStringLiteral("torrent-ids"));
  const bool associatedOnly = !byTorrent.isNull() && !byTorrent.isUndefined();
  const bool wantsResults = fields->contains(QStringLiteral("results"));
  const bool wantsCount = fields->isEmpty() || fields->contains(QStringLiteral("resultsCount"));
  const auto resultFields = wantsResults ? optionalFieldList(call.arguments.value(QStringLiteral("results-fields")))
      : std::optional{QSet<QString>{}};
  if (!resultFields) { return failure(QStringLiteral("Subscription result fields must be a list of strings.")); }

  QJsonObject rows;
  const auto selection = associatedOnly ? QJsonValue{} : call.arguments.value(QStringLiteral("ids"));
  const auto ids = selection.isString() ? QJsonArray{selection} : selection.toArray();
  if (ids.size() > 256) { return failure(QStringLiteral("Too many subscription IDs.")); }
  for (const auto& entry : ids) {
    if (!entry.isString() || entry.toString().size() > 128) {
      return failure(QStringLiteral("Invalid subscription ID."));
    }
    rows.insert(entry.toString(), QJsonObject{});
  }

  const auto catalog = subscriptionCatalog(lease_);
  if (!catalog) { return failure(QStringLiteral("Subscription data is unavailable.")); }
  if (catalog->index.rows.empty()) { return QJsonObject{{QStringLiteral("subscriptions"), rows}}; }
  const auto& stored = catalog->index.source->find("subs")->children;
  QMap<QString, qint64> linked;
  bool hideSearchTemplates = true;
  if (associatedOnly) {
    const bool recent = byTorrent == QStringLiteral("recently-active") || byTorrent == QStringLiteral("recently_active");
    const auto selected = select(recent ? QJsonValue{} : byTorrent);
    if (!selected) { return failure(QStringLiteral("Invalid subscription torrent IDs.")); }
    const auto current = library_();
    if (!current || !current->revision) { return failure(QStringLiteral("The current torrent inventory is unavailable.")); }
    auto profile = storage::readRpcProfileSnapshot(lease_, originalPluginDirectory_);
    const auto state = storage::TorrentStateStore::open(lease_);
    if (!profile || !state) { return failure(QStringLiteral("The saved torrent subscription links are unavailable.")); }
    clearAmbiguousIds(profile->identities);
    QSet<QString> eligible;
    for (const auto& torrent : current->items) { eligible.insert(torrent.hash); }
    QSet<QString> selectedHashes;
    for (const auto& hash : selected->hashes) { selectedHashes.insert(hash.toUpper()); }
    QSet<QString> catalogIds;
    for (const auto& row : catalog->index.rows) { catalogIds.insert(catalogSubscriptionId(row)); }
    unsigned visited = 0;
    for (const auto& identity : profile->identities) {
      if (identity.archived || identity.metadataDownload || !identity.hash || !identity.id ||
          (profile->hideLowNoise && identity.lowNoise.value_or(true))) { continue; }
      const auto hash = QString::fromStdString(identity.hash->hex());
      if (!eligible.contains(hash) || (!selected->all && !selectedHashes.contains(hash) && !selected->ids.contains(*identity.id))) { continue; }
      if (++visited > 256) { return failure(QStringLiteral("Too many selected torrent subscription links.")); }
      const auto row = state->loadAttributes(lease_, *identity.hash);
      if (!row) { continue; }
      const auto* attributes = row->document().find("attributes");
      const auto* association = attributes ? attributes->find(search::detail::SubscriptionDownloadMapAttribute) : nullptr;
      const auto* members = association ? association->find("s") : nullptr;
      if (!members || members->type != core::Node::Type::List || members->children.size() > 4096) { continue; }
      for (const auto& member : members->children) {
        if (member.type != core::Node::Type::Bytes) { continue; }
        const auto id = search::subscriptionId(member.bytes);
        if (!id.isEmpty() && catalogIds.contains(id)) {
          linked.insert(id, std::max(linked.value(id), static_cast<qint64>(*identity.id)));
        }
      }
    }
    if (const auto config = storage::ConfigFile::load(lease_, "biglybt.config")) {
      const auto* hide = config->document().find("subscriptions.config.hide_search_templates");
      if (hide && hide->type == core::Node::Type::Integer) { hideSearchTemplates = hide->integer != 0; }
    }
  }
  const bool subscribedOnly = call.arguments.value(QStringLiteral("subscribed-only")).toBool(true);
  auto budget = call.resultByteBudget.value_or(1024 * 1024);
  std::size_t historyFiles = 0;
  std::size_t historyInput = 0;
  const auto now = QDateTime::currentMSecsSinceEpoch();
  for (const auto& saved : catalog->index.rows) {
    const auto id = catalogSubscriptionId(saved);
    if (id.isEmpty()) { continue; }
    if (associatedOnly) {
      if (!linked.contains(id) || (hideSearchTemplates && saved.searchTemplate)) { continue; }
      if (!saved.subscribed) {
        const auto source = search::SavedSubscriptionSourceSnapshot::read(lease_, profile_, profileSession_, saved.selected);
        if (!source) { continue; }
        static const QRegularExpression developmentHost(QStringLiteral(R"(\Aazdev[0-9]+\.azureus\.com\z)"));
        const auto host = QUrl(QString::fromStdString(source->description().literalGetUrl)).host();
        if (developmentHost.match(host).hasMatch()) { continue; }
      }
    } else if (ids.isEmpty() ? subscribedOnly && !saved.subscribed : !rows.contains(id)) { continue; }
    const auto& record = stored[saved.selected.sourceIndex];
    QJsonObject row;
    const auto add = [&](QString name, QJsonValue value) {
      if (fields->isEmpty() || fields->contains(name)) { row.insert(std::move(name), std::move(value)); }
    };
    const auto integer = [&](std::string_view key) -> std::optional<qint64> {
      const auto* value = record.find(key);
      return value && value->type == core::Node::Type::Integer ? std::optional<qint64>{value->integer} : std::nullopt;
    };
    add(QStringLiteral("name"), saved.name);
    add(QStringLiteral("subscribed"), saved.subscribed);
    add(QStringLiteral("anonymous"), saved.anonymous);
    add(QStringLiteral("isSearchTemplate"), saved.searchTemplate);
    add(QStringLiteral("newResultsCount"), static_cast<qint64>(saved.unreadCount));
    add(QStringLiteral("autoDownlaod"), saved.autoDownload);
    add(QStringLiteral("tagUID"), integer("tag").value_or(-1));
    if (associatedOnly) { row.insert(QStringLiteral("torrentID"), linked.value(id)); }
    if (saved.category) { add(QStringLiteral("category"), QString::fromStdString(*saved.category)); }
    if (const auto added = integer("add_time")) { add(QStringLiteral("addedDate"), *added); }
    if (const auto popularity = integer("pop")) { add(QStringLiteral("popularity"), *popularity); }
    if (const auto publicFlag = integer("is_public")) { add(QStringLiteral("public"), *publicFlag == 1); }
    if (const auto version = integer("hupv"); version && *version <= std::numeric_limits<int>::max()) {
      add(QStringLiteral("highestVersion"), std::max<qint64>(saved.selected.version, *version));
    }
    const auto* associations = record.find("assoc");
    if (!associations || associations->type == core::Node::Type::List) {
      add(QStringLiteral("associationCount"), associations ? static_cast<qint64>(associations->children.size()) : 0);
    }
    QJsonArray results;
    if (wantsResults || wantsCount) {
      if (++historyFiles > 128) { return failure(QStringLiteral("Too many subscription histories for one reply.")); }
      const auto history = search::detail::readSubscriptionHistory(lease_, profile_, saved.selected);
      if (!history) {
        if (wantsResults || !fields->isEmpty()) { return failure(QStringLiteral("Subscription result history is unavailable.")); }
      } else {
        historyInput += history->source->originalBytes().size();
        if (historyInput > 16 * 1024 * 1024) { return failure(QStringLiteral("Subscription histories exceed the RPC read limit.")); }
        qint64 count = 0;
        for (const auto& item : history->rows) {
          if (item.deleted) { continue; }
          ++count;
          if (!wantsResults) { continue; }
          auto projection = subscriptionResult(item, *resultFields, now);
          budget -= QJsonDocument(projection).toJson(QJsonDocument::Compact).size() + 1;
          if (budget < 0) { return failure(QStringLiteral("The subscription results exceed the RPC reply limit.")); }
          results.push_back(std::move(projection));
        }
        add(QStringLiteral("resultsCount"), count);
      }
    }
    budget -= id.size() + QJsonDocument(row).toJson(QJsonDocument::Compact).size() + 17;
    if (budget < 0) { return failure(QStringLiteral("The requested subscriptions exceed the RPC reply limit.")); }
    if (wantsResults) { row.insert(QStringLiteral("results"), results); }
    rows.insert(id, row);
  }
  if ((associatedOnly || historyFiles) && lease_.sourceRevision() != catalog->revision) {
    const auto current = subscriptionCatalog(lease_);
    if (!current || !current->index.source ||
        current->index.source->originalBytes() != catalog->index.source->originalBytes()) {
      return failure(QStringLiteral("Subscriptions changed while reading the saved links or history."));
    }
  }
  return QJsonObject{{QStringLiteral("subscriptions"), rows}};
}

rpc::DispatchResult LocalRpcService::setSubscriptionResults(const rpc::Call& call) const {
  if (!subscriptionEdits_ || !authorizedSettings()) { return permission(); }
  const auto selection = call.arguments.value(QStringLiteral("ids"));
  if (!selection.isObject() || selection.toObject().size() > 32) {
    return failure(QStringLiteral("Supply a map of subscription IDs and result changes."));
  }
  QMap<QString, QMap<QString, bool>> requested;
  const auto ids = selection.toObject();
  for (auto subscription = ids.constBegin(); subscription != ids.constEnd(); ++subscription) {
    const auto fields = subscription.value().toObject();
    const auto results = fields.value(QStringLiteral("results"));
    if (subscription.key().size() > 128 || fields.size() != 1 || !results.isObject() || results.toObject().size() > 256) {
      return failure(QStringLiteral("The supported subscription change sets result read status."));
    }
    const auto commands = results.toObject();
    auto& changes = requested[subscription.key()];
    for (auto entry = commands.constBegin(); entry != commands.constEnd(); ++entry) {
      const auto fields = entry.value().toObject();
      const auto read = fields.value(QStringLiteral("subs_is_read"));
      if (entry.key().size() > 128 || fields.size() != 1 || !read.isBool()) {
        return failure(QStringLiteral("Supply a boolean read status for each result."));
      }
      changes.insert(entry.key(), read.toBool());
    }
  }

  const auto catalog = subscriptionCatalog(lease_);
  if (!catalog) { return failure(QStringLiteral("Subscription data is unavailable.")); }
  QMap<QString, const search::SubscriptionSavedRow*> byId;
  for (const auto& row : catalog->index.rows) {
    const auto id = catalogSubscriptionId(row);
    if (!id.isEmpty()) { byId.insert(id, &row); }
  }
  QJsonObject response;
  for (auto target = requested.cbegin(); target != requested.cend(); ++target) {
    const auto* row = byId.value(target.key());
    if (!row) { response.insert(target.key(), QStringLiteral("Error: Not Found")); continue; }
    if (target->isEmpty()) { continue; }
    const auto history = search::detail::readSubscriptionHistory(lease_, profile_, row->selected);
    if (!history) { response.insert(target.key(), QStringLiteral("Error: Result history is unavailable")); continue; }
    std::vector<search::SubscriptionResultEdit> edits;
    for (const auto& result : history->rows) {
      if (result.deleted) { continue; }
      const auto command = target->constFind(search::subscriptionId(result.key));
      if (command != target->cend()) {
        edits.push_back({result.key, *command ? search::SubscriptionResultAction::MarkRead : search::SubscriptionResultAction::MarkUnread});
      }
    }
    if (edits.empty()) { continue; }
    const auto saved = subscriptionEdits_(row->selected, edits);
    if (!saved) {
      response.insert(target.key(), QStringLiteral("Error: ") + QString::fromStdString(saved.error().message).left(500));
      continue;
    }
    auto refresh = call;
    refresh.arguments = {{QStringLiteral("ids"), target.key()}};
    const auto refreshed = subscriptions(refresh);
    if (refreshed && *refreshed) {
      const auto subscriptions = (**refreshed).value(QStringLiteral("subscriptions")).toObject();
      response.insert(target.key(), subscriptions.value(target.key()));
    } else { response.insert(target.key(), QStringLiteral("Changes saved. Refresh subscription history.")); }
  }
  return response;
}

rpc::DispatchResult LocalRpcService::editTag(const rpc::Call& call) const {
  if (!editTag_ || !authorizedSettings()) { return permission(); }
  TagEdit edit;
  edit.add = call.method == u"tags-add";
  const auto name = call.arguments.value(QStringLiteral("name"));
  const auto group = call.arguments.value(QStringLiteral("group"));
  const auto publicTag = call.arguments.value(QStringLiteral("public"));
  const auto validText = [](const QJsonValue& field) {
    if (field.isUndefined() || field.isNull()) { return true; }
    if (!field.isString()) { return false; }
    const auto value = field.toString();
    const auto encoded = value.toUtf8();
    return encoded.size() <= 4096 && QString::fromUtf8(encoded) == value;
  };
  if (!validText(name) || !validText(group) || (!publicTag.isUndefined() && !publicTag.isBool())) {
    return failure(QStringLiteral("Invalid tag name, group or public flag."));
  }
  if (name.isString()) { edit.name = name.toString(); }
  if (group.isString()) { edit.group = group.toString(); }
  edit.publicTag = publicTag.toBool();

  const auto uid = call.arguments.value(QStringLiteral("uid"));
  if (!uid.isUndefined() && uid.toInteger(-2) != -1) {
    const auto value = uid.toInteger(-2);
    if (value < 0 || (value >> 32) != 3 || (value & 0xffffffff) > std::numeric_limits<qint32>::max()) {
      return failure(QStringLiteral("Invalid Tag UID"));
    }
    edit.id = static_cast<qint32>(value & 0xffffffff);
  }
  if (!edit.id && (!edit.name || edit.name->isEmpty())) { return failure(QStringLiteral("name or uid missing")); }

  const auto colour = call.arguments.value(QStringLiteral("color"));
  if (!colour.isUndefined() && !colour.isNull()) {
    const auto hex = colour.toString();
    static const QRegularExpression htmlColour(QStringLiteral("^#[0-9a-fA-F]{1,8}\\z"));
    if (!htmlColour.match(hex).hasMatch()) { return failure(QStringLiteral("Invalid tag colour.")); }
    auto value = QStringView(hex).sliced(1).toUInt(nullptr, 16);
    // Preserve xmwebui's channel extraction for its short HTML colour form.
    if (hex.size() == 4) { edit.colour = std::array{int((value >> 8 & 15) << 4), int((value >> 8 & 4) << 4), int((value & 15) << 4)}; }
    else {
      if (hex.size() == 9) { value >>= 8; }
      edit.colour = std::array{int(value >> 16 & 255), int(value >> 8 & 255), int(value & 255)};
    }
  }
  const auto constraint = call.arguments.value(QStringLiteral("constraint"));
  if (!constraint.isUndefined() && !constraint.isNull() && !constraint.isObject()) {
    return failure(QStringLiteral("Supply a map of tag constraint fields."));
  }
  if (const auto fields = constraint.toObject(); !fields.isEmpty()) {
    const auto expression = fields.value(QStringLiteral("text"));
    const auto mode = fields.value(QStringLiteral("mode"));
    const auto enabled = fields.value(QStringLiteral("enabled"));
    if (!validText(expression) || !validText(mode) || (!enabled.isUndefined() && !enabled.isBool())) {
      return failure(QStringLiteral("Invalid tag constraint text, mode or enabled flag."));
    }
    edit.constraint = core::SavedTagConstraint{
        expression.toString().toStdString(), mode.toString(QStringLiteral("am=0;")).toStdString(), enabled.toBool(true)};
  }

  const auto saved = editTag_(edit);
  if (!saved) { return failure(QString::fromStdString(saved.error().message)); }
  const qint64 tagUid = (qint64{3} << 32) | saved->id;
  QJsonObject row{{QStringLiteral("uid"), tagUid}, {QStringLiteral("id"), saved->id}};
  const auto tagConfig = manualTagConfig_ ? manualTagConfig_() : nullptr;
  const auto* record = manualTagRecord(tagConfig.get(), saved->id);
  if (const auto source = library_(); source && source->tagStrip) {
    const auto tags = manualRpcTags(source->tagStrip);
    if (const auto tag = tags.constFind(tagUid); tag != tags.cend()) {
      row = manualTagRow(**tag, tagUid, {}, record);
    }
  }
  if (row.size() == 2) {
    const auto property = manualTagConstraint(record);
    if (!property.isEmpty()) { row.insert(QStringLiteral("constraint"), property); }
    const auto* config = record ? record->find("c") : nullptr;
    row.insert(QStringLiteral("file-location"), manualTagFileLocations(config));
    row.insert(QStringLiteral("limit"), manualTagLimit(config));
  }
  row.insert(QStringLiteral("canBePublic"), saved->canBePublic);
  row.insert(QStringLiteral("public"), saved->publicTag);
  row.insert(QStringLiteral("auto_add"), saved->autoAdd);
  row.insert(QStringLiteral("auto_remove"), saved->autoRemove);
  return row;
}

rpc::DispatchResult LocalRpcService::addTorrent(const rpc::Call& call) const {
  if (!addTorrent_) { return permission(); }
  const auto settings = authorizedSettings();
  if (!settings) { return permission(); }
  const auto metainfo = call.arguments.value(QStringLiteral("metainfo"));
  const auto filename = call.arguments.value(QStringLiteral("filename"));
  RpcTorrentAddRequest request;
  if (!filename.isUndefined() && metainfo.isUndefined()) {
    const auto uri = filename.toString();
    if (!uri.startsWith(u"magnet:?") || uri.size() > 8192 || uri.contains(QChar::Null) ||
        QString::fromUtf8(uri.toUtf8()) != uri) {
      return failure(QStringLiteral("Supply a valid magnet URI or base64 torrent metainfo."));
    }
    for (const auto& key : call.arguments.keys()) {
      if (key != u"filename" && key != u"paused" && key != u"name" && key != u"download-dir" &&
          !(call.jsonrpc2 && key == u"download_dir")) {
        return failure(QStringLiteral("Unsupported magnet intake option."));
      }
    }
    const auto name = call.arguments.value(QStringLiteral("name"));
    if ((!name.isUndefined() && !name.isString()) || name.toString().toUtf8().size() > 512 ||
        name.toString().contains(QChar::Null) || QString::fromUtf8(name.toString().toUtf8()) != name.toString()) {
      return failure(QStringLiteral("Invalid magnet name."));
    }
    request.magnet = uri;
    request.friendlyName = name.toString();
  } else {
    if (!metainfo.isString() || metainfo.toString().size() > 1024 * 1024) {
      return failure(QStringLiteral("Supply base64 torrent metainfo."));
    }
    const auto decoded = QByteArray::fromBase64Encoding(metainfo.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || decoded.decoded.isEmpty()) { return failure(QStringLiteral("Torrent metainfo is invalid base64.")); }
    request.metainfo = decoded.decoded;
  }
  const auto argument = [&](QString name) {
    auto value = call.arguments.value(name);
    if (call.jsonrpc2 && value.isUndefined()) { value = call.arguments.value(name.replace(u'-', u'_')); }
    return value;
  };
  const auto directory = argument(QStringLiteral("download-dir"));
  const auto paused = argument(QStringLiteral("paused"));
  const auto sequential = argument(QStringLiteral("sequential"));
  if ((!directory.isUndefined() && !directory.isString()) || (!paused.isUndefined() && !paused.isBool()) ||
      (!sequential.isUndefined() && !sequential.isBool())) { return failure(QStringLiteral("Invalid torrent intake options.")); }
  const auto defaultStopped = originalInteger(settings->document(), startStopped, 0);
  const auto autoPause = originalInteger(settings->document(), autoPauseStopped, 0);
  if (!defaultStopped || !autoPause) { return failure(QStringLiteral("The saved torrent start settings are invalid.")); }
  const auto intakeName = [](QString name) -> std::optional<QString> {
    // Java String.trim() removes only leading and trailing units through U+0020.
    auto view = QStringView(name);
    while (!view.isEmpty() && view.front().unicode() <= 32) { view = view.sliced(1); }
    while (!view.isEmpty() && view.back().unicode() <= 32) { view = view.chopped(1); }
    const auto encoded = view.toUtf8();
    if (encoded.size() > 4096 || encoded.contains('\0') || encoded.contains('\r') || encoded.contains('\n') ||
        QString::fromUtf8(encoded) != view) { return {}; }
    return view.toString();
  };
  const auto category = call.arguments.value(QStringLiteral("vuze_category"));
  if (!category.isUndefined() && !category.isNull()) {
    const auto name = intakeName(category.toString());
    if (!category.isString() || !name || (!name->isEmpty() &&
        !core::editSavedCategories("de", core::SavedCategoryCreate{name->toStdString()}))) {
      return failure(QStringLiteral("Invalid torrent category."));
    }
    if (!name->isEmpty()) { request.category = name->toStdString(); }
  }
  const auto tags = call.arguments.value(QStringLiteral("vuze_tags"));
  if (!tags.isUndefined() && !tags.isNull()) {
    if (!tags.isArray() || tags.toArray().size() > 32) { return failure(QStringLiteral("Invalid torrent tag list.")); }
    for (const auto& row : tags.toArray()) {
      const auto name = intakeName(row.toString());
      if (!row.isString() || !name) { return failure(QStringLiteral("Invalid torrent tag name.")); }
      if (!name->isEmpty() && !request.tags.contains(*name)) { request.tags.push_back(*name); }
    }
  }
  request.stopped = paused.toBool() || *defaultStopped != 0;
  request.sequential = sequential.toBool();
  request.pauseAfterImport = request.stopped && *autoPause != 0;
  if (directory.isString()) { request.directory = directory.toString(); }
  else if (const auto* saved = settings->document().find("Default save path"); saved && saved->type == core::Node::Type::Bytes) {
    const auto bytes = QByteArrayView(saved->bytes.data(), static_cast<qsizetype>(saved->bytes.size()));
    request.directory = QString::fromUtf8(bytes);
    if (request.directory.toUtf8() != bytes) { return failure(QStringLiteral("The saved download directory is invalid.")); }
  }
  const auto pathBytes = request.directory.toUtf8();
  if (pathBytes.size() > 4096 || pathBytes.contains('\0') || QString::fromUtf8(pathBytes) != request.directory) {
    return failure(QStringLiteral("The download directory is invalid."));
  }
  const auto fileIndices = [&](QString name, std::vector<std::size_t>& out) {
    const auto value = argument(std::move(name));
    if (value.isUndefined()) { return true; }
    if (!value.isArray()) { return false; }
    const auto rows = value.toArray();
    if (rows.size() > 100000) { return false; }
    out.reserve(static_cast<std::size_t>(rows.size()));
    for (const auto& row : rows) {
      const auto index = row.toInteger(-1);
      if (index < 0 || index >= 100000) { return false; }
      out.push_back(static_cast<std::size_t>(index));
    }
    return true;
  };
  std::vector<std::size_t> normal;
  if (!fileIndices(QStringLiteral("files-wanted"), request.wanted) || !fileIndices(QStringLiteral("files-unwanted"), request.unwanted) ||
      !fileIndices(QStringLiteral("priority-high"), request.high) || !fileIndices(QStringLiteral("priority-low"), request.low) ||
      !fileIndices(QStringLiteral("priority-normal"), normal)) { return failure(QStringLiteral("Invalid torrent file index list.")); }

  const auto receipt = addTorrent_(request, originalPluginDirectory_);
  if (!receipt) { return failure(QString::fromStdString(receipt.error().message).left(512)); }
  QJsonObject torrent{{QStringLiteral("name"), receipt->name}, {QStringLiteral("hashString"), receipt->hash}};
  if (receipt->id) { torrent.insert(QStringLiteral("id"), *receipt->id); }
  if (!receipt->warning.isEmpty()) { torrent.insert(QStringLiteral("warning"), receipt->warning); }
  if (call.jsonrpc2) { torrent.insert(QStringLiteral("hash_string"), receipt->hash); }
  QJsonObject response{{receipt->duplicate ? QStringLiteral("torrent-duplicate") : QStringLiteral("torrent-added"), torrent}};
  if (call.jsonrpc2) { response.insert(receipt->duplicate ? QStringLiteral("torrent_duplicate") : QStringLiteral("torrent_added"), torrent); }
  return response;
}

rpc::DispatchResult LocalRpcService::lifecycle(const rpc::Call& call) {
  if (!lifecycle_ || !authorizedSettings()) { return permission(); }
  const auto command = call.arguments.value(QStringLiteral("cmd")).toString();
  if (command == u"status") { return QJsonObject{{QStringLiteral("state"), lifecycle_.state()}}; }
  const bool restart = command == u"restart";
  if (!restart && command != u"close") {
    if (command.isEmpty()) { return failure(QStringLiteral("cmd missing")); }
    return failure(QStringLiteral("Unsupported lifecycle command: %1").arg(command.left(128)));
  }
  if (auto accepted = lifecycle_.prepare(restart)) {
    if (call.replyCommit) { *call.replyCommit = std::move(accepted); }
    else { accepted(); }
  }
  return QJsonObject{};
}

rpc::DispatchResult LocalRpcService::dispatch(const rpc::Call& call) {
  if (call.method == u"config-get") { return configuration(call); }
  if (call.method == u"config-set") { return writeConfiguration(call); }
  if (call.method == u"vuze-lifecycle") { return lifecycle(call); }
  if (call.method == u"vuze-pairing") { return pairingSettings(call); }
  if (call.method == u"tags-get-list") {
    const auto tagConfig = manualTagConfig_ ? manualTagConfig_() : nullptr;
    return listTags(call, library_(), tagConfig.get(), lease_);
  }
  if (call.method == u"tags-add" || call.method == u"tags-set") { return editTag(call); }
  if (call.method == u"subscription-get") { return subscriptions(call); }
  if (call.method == u"subscription-set") { return setSubscriptionResults(call); }
  if (call.method == u"vuze-search-start" || call.method == u"vuze-search-get-results" || call.method == u"vuze-search-cancel") {
    if (!search_) { return failure(QStringLiteral("Saved search is unavailable.")); }
    const auto result = search_(call);
    if (!result) { return failure(QString::fromStdString(result.error().message)); }
    return *result;
  }
  if (call.method == u"free-space") { return freeSpace(call); }
  if (call.method == u"torrent-start-all") { return controlTorrents(call, core::DownloadAction::Start); }
  if (call.method == u"torrent-stop-all") { return controlTorrents(call, core::DownloadAction::Stop); }
  if (call.method == u"torrent-add") { return addTorrent(call); }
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
  const auto trackerStatsName = call.jsonrpc2 ? QStringLiteral("tracker_stats") : QStringLiteral("trackerStats");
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
  const auto tags = requested->tagUids ? manualRpcTags(current->tagStrip) : ManualRpcTags{};
  const auto tagUidsName = call.jsonrpc2 ? QStringLiteral("tag_uids") : QStringLiteral("tag-uids");
  std::vector<std::pair<qint64, QJsonObject>> rows;
  for (const auto& torrent : current->items) {
    if (hiddenInventory_.contains(torrent.hash)) { continue; }
    const auto id = persistedIds_.value(torrent.hash, 0);
    if (!selected->matches(torrent.hash, id)) { continue; }
    if (id <= 0) { return failure(QStringLiteral("A selected torrent needs a unique current RPC ID.")); }
    if (pendingMagnet_ && pendingMagnet_->receipt.hash == torrent.hash) {
      const auto& pending = *pendingMagnet_;
      if (requested->files || requested->fileStats || requested->directory || requested->tagUids ||
          requested->seedRatioLimit || requested->seedRatioMode || !requested->transfers.isEmpty() ||
          !requested->rateLimits.isEmpty() || !requested->peerCounts.isEmpty() || !requested->peerActivity.isEmpty()) {
        return failure(QStringLiteral("The requested fields are unavailable until magnet metadata arrives."));
      }
      const bool failed = torrent.downloadError;
      auto item = torrentFields(*requested, call.jsonrpc2, id, torrent.hash, pending.receipt.name, -1);
      if (requested->status) { addTorrentStatus(item, {failed ? 0 : 4, 50}); }
      if (wantsErrors) { addError(item, failed ? 3 : 0, failed ? QStringLiteral("Magnet metadata unavailable") : QString{}); }
      if (requested->selectedPercent) { item.insert(selectedPercentName, 0.0); }
      if (requested->selectedSize) { item.insert(selectedSizeName, -1); }
      if (requested->selectedRemaining) { item.insert(selectedRemainingName, -1); }
      if (requested->added) { item.insert(addedName, pending.added); }
      if (requested->started) { item.insert(startedName, pending.added); }
      if (requested->activity) { item.insert(activityName, 0); }
      if (requested->activityRelative) { item.insert(relativeActivityName, 0); }
      if (requested->position) { item.insert(positionName, 0); }
      if (requested->force) { item.insert(forceName, false); }
      if (requested->haveValid) { item.insert(haveValidName, 0); }
      if (requested->haveUnchecked) { item.insert(haveUncheckedName, 0); }
      if (requested->desiredAvailable) { item.insert(desiredAvailableName, 0); }
      if (requested->finished) { item.insert(finishedName, false); }
      if (requested->corrupt) { item.insert(corruptName, 0); }
      if (requested->eta) { item.insert(QStringLiteral("eta"), -1); }
      if (requested->uploadRatio) { item.insert(ratioName, 0); }
      if (requested->stalled) { item.insert(stalledName, false); }
      if (requested->recheckProgress) { item.insert(recheckName, 0.0); }
      if (requested->trackers) { item.insert(QStringLiteral("trackers"), QJsonArray{}); }
      if (requested->trackerStats) { item.insert(trackerStatsName, QJsonArray{}); }
      if (requested->peers) { item.insert(QStringLiteral("peers"), QJsonArray{}); }
      addMetadata(item, {QString{}, QString{}, pending.added, 0, false, 0, 0, failed ? 1.0 : 0.0},
          requested->metadata, call.jsonrpc2);
      rows.emplace_back(id, std::move(item));
      continue;
    }
    const bool savedMetadataDownload = metadataDownloads_.contains(torrent.hash);
    if (requested->size && !savedMetadataDownload && (!torrent.bytes || *torrent.bytes < 0)) {
      return failure(QStringLiteral("A selected torrent size is unavailable."));
    }
    auto item = torrentFields(*requested, call.jsonrpc2, id, torrent.hash, torrent.name, torrent.bytes.value_or(0));
    if (requested->tagUids && current->tagStrip) {
      QJsonArray uids;
      for (auto tag = tags.cbegin(); tag != tags.cend(); ++tag) {
        if ((*tag)->membershipKnown && (*tag)->hashes.contains(torrent.hash)) { uids.push_back(tag.key()); }
      }
      if (!chargeDetailBytes(QJsonDocument(uids).toJson(QJsonDocument::Compact).size())) {
        return failure(QStringLiteral("The requested torrent tags exceed the RPC reply limit."));
      }
      item.insert(tagUidsName, uids);
    }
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
        needRestoredCompletion || requested->trackers || requested->trackerStats || requested->files || failedBytes != 0 ||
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
          .storedTrackers = requested->trackers || requested->trackerStats,
          .fileNames = requested->files && fileListSelection->name,
          .fileRowsLimit = wantsFileRows ? std::optional{remainingFileCensus} : std::nullopt,
          .fileMetadata = wantsFileRows || savedMetadataDownload || wantsProgress || !requested->metadata.isEmpty(),
          .fileWanted = wantsFileWanted || (requested->files && selectedFiles.stats.wanted),
          .metadataFileProgress = requested->haveValid,
          .desiredAvailable = sampleDesiredAvailability,
          .trackerStats = requested->trackerStats};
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
        const auto trackers = trackerRows(*details, remainingTrackerBytes);
        if (!trackers) { return failure(QStringLiteral("The selected tracker list exceeds the RPC reply bound.")); }
        item.insert(QStringLiteral("trackers"), *trackers);
      }
      if (requested->trackerStats) {
        if (currentDetails->admission != torrent.providerAdmission || !details->storedTrackers || !details->trackerTerminals) {
          return failure(QStringLiteral("The selected torrent's tracker statistics are unavailable."));
        }
        const auto stats = trackerRows(*details, remainingTrackerBytes, true, call.jsonrpc2);
        if (!stats) { return failure(QStringLiteral("The selected tracker statistics are unavailable or exceed the RPC reply bound.")); }
        item.insert(trackerStatsName, *stats);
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
    if (requested->trackerStats) { item.insert(trackerStatsName, QJsonArray{}); }
    if (requested->trackers) {
      QJsonArray trackers;
      const auto name = archive.tracker ? QJsonValue(QString::fromStdString(*archive.tracker)) : QJsonValue(QJsonValue::Null);
      if (call.jsonrpc2 && (name.toString().size() > static_cast<qsizetype>(core::MaximumIntakeTrackerUrlBytes) ||
          !appendTracker(trackers, name, remainingTrackerBytes))) {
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
  if ((recent || requested->files || requested->peers || requested->trackerStats) && call.resultByteBudget &&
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
