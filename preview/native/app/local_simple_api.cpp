// SPDX-License-Identifier: GPL-2.0-or-later
#include "local_simple_api.hpp"

#include "application_settings.hpp"
#include "biglybtc/saved_categories.hpp"
#include "download_archive.hpp"
#include "download_history_store.hpp"
#include "plugin_settings.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <map>
#include <numeric>

namespace biglybtc::app {
namespace {
using Code = storage::ErrorCode;
namespace rpc = plugins::rpc;
constexpr auto pluginId = "azintsimpleapi";
constexpr QByteArrayView credentialOwner("simpleapi");
constexpr qsizetype maxApiReply = 1024 * 1024 - 1;

struct ApiSettings {
  quint16 port;
  rpc::HttpCredentials credentials;
};

std::expected<ApiSettings, storage::Error> readSettings(const storage::ProfileLease& lease) {
  const auto file = storage::ConfigFile::load(lease, "biglybt.config", storage::ApplicationSettingsLimits);
  if (!file) { return std::unexpected(file.error()); }
  const auto& document = file->document();
  if (file->recoverySource() != storage::RecoverySource::Primary || document.root().type != core::Node::Type::Dictionary) {
    return std::unexpected(storage::Error{Code::Conflict, "The current Simple API settings are unavailable"});
  }
  auto binding = storage::originalPluginBinding(pluginId, pluginId);
  if (!binding) { return std::unexpected(storage::Error{Code::InvalidFormat, binding.error().message}); }
  storage::OriginalPluginSettings settings(document, *binding);
  const bool enabled = settings.loadedAtStartup() && settings.boolean("Enable", false);
  const bool passwordEnabled = settings.boolean("Password Enable", false);
  const auto port = settings.longInteger("Port", 6906);
  if (!enabled || !settings.wrongTypes().empty() || port <= 0 || port > 65535) {
    return std::unexpected(storage::Error{Code::Unsupported, "Enable the saved Simple API listener and select a valid port"});
  }
  const auto supported = [&](std::string_view key, std::initializer_list<QByteArrayView> allowed) {
    const auto* value = document.find(binding->configPrefix + std::string(key));
    if (!value) { return true; }
    if (value->type != core::Node::Type::Bytes) { return false; }
    const auto text = QByteArrayView(value->bytes).toByteArray().toLower();
    return std::ranges::any_of(allowed, [&](QByteArrayView candidate) { return text == candidate; });
  };
  if (passwordEnabled || !supported("Protocol", {"http"}) || !supported("Access", {"local"}) ||
      !supported("Bind IP", {"", "127.0.0.1", "localhost"})) {
    return std::unexpected(storage::Error{Code::Unsupported, "The saved Simple API settings require a different listener"});
  }
  const auto* key = document.find(binding->configPrefix + "apikey");
  const auto credentials = key && key->type == core::Node::Type::Bytes && key->bytes.find('\0') == std::string_view::npos ?
      rpc::HttpCredentials::fromBasic(credentialOwner, QByteArrayView(key->bytes)) : std::nullopt;
  if (!credentials) {
    return std::unexpected(storage::Error{Code::InvalidFormat, "The saved Simple API key is unavailable"});
  }
  return ApiSettings{static_cast<quint16>(port), *credentials};
}

std::optional<QHash<QByteArray, QByteArray>> query(QByteArrayView target) {
  if (target.size() > 2048 || !target.startsWith("/?")) { return {}; }
  QHash<QByteArray, QByteArray> result;
  for (const auto& field : target.sliced(2).toByteArray().split('&')) {
    const auto separator = field.indexOf('=');
    if (separator < 0) { continue; }
    const auto name = field.first(separator).toLower();
    if (name != "apikey" && name != "method" && name != "hash" && name != "calc_root_hashes" &&
        name != "tag" && name != "category" && name != "subscription_id" && name != "subscription_result_id" && name != "subscription_result_ids") { continue; }
    if (result.contains(name)) { return {}; }
    auto value = field.sliced(separator + 1);
    for (qsizetype i = 0; i < value.size(); ++i) {
      if (value.at(i) != '%') { continue; }
      const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); };
      if (i + 2 >= value.size() || !hex(value.at(i + 1)) || !hex(value.at(i + 2))) { return {}; }
      i += 2;
    }
    value.replace('+', ' ');
    result.insert(name, QByteArray::fromPercentEncoding(value));
  }
  return result;
}

QByteArray decodeHash(QByteArray hash) {
  hash = hash.trimmed().toUpper();
  if ((hash.size() == 40 || hash.size() == 64) && std::ranges::all_of(hash, [](char digit) {
    return (digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F');
  })) { return QByteArray::fromHex(hash); }
  if (hash.size() != 32 && hash.size() != 52) { return {}; }
  constexpr QByteArrayView alphabet("ABCDEFGHIJKLMNOPQRSTUVWXYZ234567");
  QByteArray decoded;
  decoded.reserve(hash.size() * 5 / 8);
  unsigned buffer = 0, bits = 0;
  for (const auto character : hash) {
    const auto digit = alphabet.indexOf(character);
    if (digit < 0) { return {}; }
    buffer = (buffer << 5) | static_cast<unsigned>(digit);
    bits += 5;
    if (bits >= 8) {
      bits -= 8;
      decoded.append(static_cast<char>((buffer >> bits) & 0xff));
    }
  }
  return decoded;
}

bool appendJsonRow(QByteArray& result, const QJsonObject& row) {
  const auto encoded = QJsonDocument(row).toJson(QJsonDocument::Compact);
  if (result.size() + encoded.size() + 2 > maxApiReply) { return false; }
  if (result.size() > 1) { result.append(','); }
  result.append(encoded);
  return true;
}

QJsonArray tagNames(const std::vector<std::string>& names) {
  QJsonArray tags;
  for (const auto& name : names) { tags.append(QString::fromUtf8(name)); }
  return tags;
}

QJsonValue archivedText(const std::optional<std::string>& text) {
  return text ? QJsonValue(QString::fromUtf8(*text)) : QJsonValue(QJsonValue::Null);
}

} // namespace

std::expected<void, storage::Error> LocalSimpleApi::checkSettings(const storage::ProfileLease& lease) {
  const auto settings = readSettings(lease);
  if (!settings) { return std::unexpected(settings.error()); }
  return {};
}

LocalSimpleApi::LocalSimpleApi(const storage::ProfileLease& lease, Library library, TorrentFiles torrentFiles,
    EditTag editTag, SetCategory setCategory, MarkResultsRead markResultsRead, LocalRpcLifecycle::Request lifecycle)
    : lease_(lease), library_(std::move(library)), torrentFiles_(std::move(torrentFiles)),
      editTag_(std::move(editTag)), setCategory_(std::move(setCategory)), markResultsRead_(std::move(markResultsRead)), lifecycle_(std::move(lifecycle)) {}

std::expected<quint16, storage::Error> LocalSimpleApi::start() {
  const auto settings = readSettings(lease_);
  if (!settings) { return std::unexpected(settings.error()); }
  if (!listener_.startLocalGet(settings->port, [this](QByteArrayView target) { return get(target); })) {
    return std::unexpected(storage::Error{Code::Io, "Cannot start the Simple API listener"});
  }
  return listener_.port();
}

void LocalSimpleApi::poll() {
  loop_.processEvents(QEventLoop::AllEvents, QDeadlineTimer(5));
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

rpc::LocalGetReply LocalSimpleApi::get(QByteArrayView target) {
  if (!target.startsWith("/?")) { return {404}; }
  const auto args = query(target);
  if (!args) { return {400}; }
  const auto settings = readSettings(lease_);
  const auto key = args->value("apikey");
  if (!settings || settings->port != listener_.port() || key.isEmpty() || key.size() > 256 ||
      !settings->credentials.matches(credentialOwner.toByteArray() + ':' + key)) { return {403}; }
  const auto method = args->value("method").toLower();
  if (method == "test") { return {200, "OK"}; }
  if (method == "listdownloads") { return listDownloads(); }
  if (method == "listarchiveddownloads") { return listArchive(); }
  if (method == "listdownloadhistory") { return listHistory(); }
  if (method == "restart" || method == "shutdown") {
    return {.status = 200, .commit = lifecycle_.prepare(method == "restart")};
  }
  const bool manualTag = method == "addtag" || method == "removetag";
  if (manualTag || method == "setcategory" || method == "addcategory") {
    const auto raw = args->value("hash").trimmed();
    const auto bytes = decodeHash(raw);
    if (bytes.size() != 20 && bytes.size() != 32) { return {400, "Invalid torrent hash."}; }
    if (raw.size() == 52 && !QByteArray("AQ").contains(raw.toUpper().back())) {
      return {400, "Invalid torrent hash."};
    }
    const auto hash = core::TorrentHash::parse(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
    if (!hash) { return {400, "Invalid torrent hash."}; }
    const auto library = library_();
    if (!library) { return {503, "The current library is unavailable."}; }
    const auto count = std::ranges::count(library->items, QString::fromStdString(hash->hex()), &ui::LibraryItem::hash);
    if (!count) { return {404, "Download not found."}; }
    if (count != 1) { return {409, "Ambiguous download."}; }
    // removetag requires tag. The other methods also accept category.
    const auto category = args->constFind(method == "removetag" || args->contains("tag") ? "tag" : "category");
    if (category == args->cend()) { return {500, "missing parameter"}; }
    if (manualTag) {
      const auto name = QString::fromUtf8(*category);
      if (name.toUtf8() != *category || name.trimmed().isEmpty() ||
          std::ranges::any_of(name, [](QChar c) { return c.category() == QChar::Other_Control; })) {
        return {400, "Invalid manual tag."};
      }
      const auto saved = editTag_(*hash, name, method == "addtag");
      if (!saved) {
        if (saved.error().code == Code::Missing) { return {500, "Tag not found."}; }
        return {503, "Review the manual tag membership before retrying."};
      }
      return {200};
    }
    std::optional<std::string> name;
    if (!category->isEmpty()) {
      const auto decoded = QString::fromUtf8(*category);
      if (decoded.toUtf8() != *category || decoded.trimmed().isEmpty() || category->contains(char(0)) ||
          !core::editSavedCategories("de", core::SavedCategoryCreate{category->toStdString()})) {
        return {400, "Invalid category."};
      }
      name = category->toStdString();
    }
    const auto result = setCategory_(*hash, name);
    if (!result) { return {503, "Check the category definition and download assignment before retrying."}; }
    return {200};
  }
  if (method == "markresultsread") {
    const auto subscription = args->constFind("subscription_id");
    if (subscription == args->cend()) { return {500, "missing 'subscription_id' parameter"}; }
    QSet<QString> ids;
    const auto single = args->constFind("subscription_result_id");
    if (single != args->cend()) {
      ids.insert(QString::fromLatin1(single->toUpper()));
    } else {
      const auto multiple = args->constFind("subscription_result_ids");
      if (multiple == args->cend()) { return {500, "missing 'subscription_result_id(s)' parameter"}; }
      for (const auto& field : multiple->split(',')) {
        const auto id = field.trimmed();
        if (!id.isEmpty()) { ids.insert(QString::fromLatin1(id.toUpper())); }
      }
    }
    if (ids.size() > 256) { return {400, "Too many subscription result IDs."}; }
    const auto saved = markResultsRead_(QString::fromUtf8(*subscription), ids);
    if (!saved) {
      if (saved.error().code == Code::Missing) { return {500, "The subscription was not found."}; }
      return {503, "The saved subscription results could not be updated."};
    }
    return {200};
  }
  if (method == "listfiles") {
    const auto calculate = args->value("calc_root_hashes").toLower();
    if (calculate == "true" || calculate == "y" || calculate == "1") {
      return {501, "Simple API root hash calculation is unavailable."};
    }
    if (args->contains("calc_root_hashes") && calculate != "false" && calculate != "n" && calculate != "0") {
      return {400, "Invalid calc_root_hashes value."};
    }
    return listFiles(args->value("hash"));
  }
  return {501, "The requested Simple API method is unavailable."};
}

rpc::LocalGetReply LocalSimpleApi::listDownloads() const {
  const auto library = library_();
  if (!library || library->items.size() > 4096) { return {503, "The current library is unavailable."}; }
  QByteArray downloads("[");
  const QDeadlineTimer deadline(1000);
  for (const auto& item : library->items) {
    if (deadline.hasExpired()) { return {503, "The Simple API library query timed out."}; }
    const auto bytes = QByteArray::fromHex(item.hash.toLatin1());
    const auto hash = core::TorrentHash::parse(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
    if (!hash || item.savePath.isEmpty()) { continue; }
    const auto torrent = engine::queryTorrent(lease_, *hash);
    if (!torrent) { continue; }
    QJsonArray tags;
    if (library->tagStrip) {
      for (const auto& chip : library->tagStrip->chips) {
        if (chip.kind == ui::TagChipKind::Manual && chip.membershipKnown && chip.hashes.contains(item.hash)) {
          tags.append(chip.name);
        }
      }
    }
    const QFileInfo location(item.savePath);
    const bool file = !torrent->originalMultifile || location.isFile();
    QJsonObject row{{QStringLiteral("DisplayName"), item.name}, {QStringLiteral("InfoHash"), item.hash},
        {QStringLiteral("SavePath"), item.savePath}, {QStringLiteral("SavePathType"), file ? "File" : "Directory"},
        {QStringLiteral("Tags"), tags}};
    if (!appendJsonRow(downloads, row)) { return {503, "The library reply exceeds the Simple API size limit."}; }
  }
  return {200, std::move(downloads) + ']', true};
}

rpc::LocalGetReply LocalSimpleApi::listArchive() const {
  const auto source = storage::readDownloadArchive(lease_);
  if (!source) { return {503, "The saved download archive is unavailable."}; }
  const auto* records = source->source ? source->source->document().find("stubs") : nullptr;
  std::vector<std::size_t> order(source->stubs.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  std::ranges::stable_sort(order, std::greater<>{}, [&](std::size_t index) {
    return source->stubs[index].metadata.archivedMillis;
  });
  QByteArray downloads("[");
  for (const auto index : order) {
    const auto& row = source->stubs[index];
    if (!row.hash) { continue; }
    const auto& entry = row.metadata;
    QJsonObject result{{QStringLiteral("DisplayName"), archivedText(entry.name)},
        {QStringLiteral("InfoHash"), QString::fromStdString(row.hash->hex())},
        {QStringLiteral("SavePath"), archivedText(entry.savePath)}, {QStringLiteral("AddTime"), static_cast<qint64>(entry.archivedMillis)},
        {QStringLiteral("CompleteTime"), static_cast<qint64>(entry.completedMillis)}, {QStringLiteral("Size"), static_cast<qint64>(entry.size)}};
    const auto* tags = records ? records->children[index].find("t") : nullptr;
    if (tags && tags->type == core::Node::Type::List) { result.insert(QStringLiteral("Tags"), tagNames(entry.tags)); }
    if (!appendJsonRow(downloads, result)) { return {503, "The archive reply exceeds the Simple API size limit."}; }
  }
  return {200, std::move(downloads) + ']', true};
}

rpc::LocalGetReply LocalSimpleApi::listHistory() const {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  const auto owner = storage::DownloadHistoryStore::open(lease_, {}, deadline);
  if (!owner) { return {503, "The saved download history is unavailable."}; }
  const auto history = (*owner)->snapshot();
  if (!history || history->review() != storage::DownloadHistoryReadOnly::None) {
    return {503, "The saved download history needs review."};
  }
  const auto archive = storage::readDownloadArchive(lease_);
  if (!archive) { return {503, "The saved download archive is unavailable."}; }
  std::map<QString, qint64> archiveDates;
  for (const auto& row : archive->stubs) {
    if (row.hash) { archiveDates.try_emplace(QString::fromStdString(row.hash->hex()), row.metadata.archivedMillis); }
  }
  std::vector<const core::SavedDownloadHistoryRecord*> rows;
  for (const auto side : {storage::DownloadHistorySide::Active, storage::DownloadHistorySide::Dead}) {
    if (const auto* records = history->history(side)) {
      for (const auto& entry : records->records) { rows.push_back(&entry); }
    }
  }
  std::ranges::stable_sort(rows, std::greater<>{}, [](const auto* row) { return row->addTime; });
  QByteArray downloads("[");
  for (const auto* entry : rows) {
    if (std::chrono::steady_clock::now() >= deadline) { return {503, "The Simple API history query timed out."}; }
    const auto hash = entry->hash ? QString::fromLatin1(QByteArrayView(*entry->hash).toByteArray().toHex().toUpper()) :
        QStringLiteral("");
    const auto archived = archiveDates.find(hash);
    const QJsonObject row{{QStringLiteral("DisplayName"), QString::fromUtf8(entry->name)},
        {QStringLiteral("InfoHash"), hash}, {QStringLiteral("SavePath"), QString::fromUtf8(entry->saveLocation)},
        {QStringLiteral("AddTime"), static_cast<qint64>(entry->addTime)}, {QStringLiteral("CompleteTime"), static_cast<qint64>(entry->completeTime)},
        {QStringLiteral("RemoveTime"), static_cast<qint64>(entry->removeTime)},
        {QStringLiteral("ArchiveTime"), archived == archiveDates.end() ? qint64{0} : archived->second},
        {QStringLiteral("Size"), static_cast<qint64>(entry->size)}, {QStringLiteral("Tags"), tagNames(entry->tags)}};
    if (!appendJsonRow(downloads, row)) { return {503, "The history reply exceeds the Simple API size limit."}; }
  }
  return {200, std::move(downloads) + ']', true};
}

rpc::LocalGetReply LocalSimpleApi::listFiles(QByteArray argument) const {
  const auto bytes = decodeHash(std::move(argument));
  const auto hash = core::TorrentHash::parse(std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
  if (!hash) { return {400, "Invalid torrent hash."}; }
  const auto library = library_();
  if (!library) { return {503, "The current library is unavailable."}; }
  auto find = [&](const QByteArray& identity) {
    const auto lookup = QString::fromLatin1(identity.toHex().toUpper());
    return std::ranges::find(library->items, lookup, &ui::LibraryItem::hash);
  };
  auto selected = find(bytes);
  if (selected == library->items.end() && bytes.size() == 32) { selected = find(bytes.first(20)); }
  if (selected == library->items.end()) { return {404, "Download not found."}; }
  const auto identity = QByteArray::fromHex(selected->hash.toLatin1());
  const auto member = core::TorrentHash::parse(std::string_view(identity.constData(), static_cast<std::size_t>(identity.size())));
  if (!member) { return {503, "The saved torrent identity is unavailable."}; }
  const auto torrent = torrentFiles_(*member);
  if (!torrent || !torrent->fileStatistics || !torrent->absoluteFilePaths ||
      torrent->fileStatistics->size() != torrent->entries.size() ||
      torrent->absoluteFilePaths->size() != torrent->entries.size()) {
    return {503, "Current download file details are unavailable."};
  }
  QByteArray files("[");
  for (std::size_t index = 0; index < torrent->entries.size(); ++index) {
    const auto& file = torrent->entries[index];
    const auto& progress = (*torrent->fileStatistics)[index];
    const auto relative = QString::fromUtf8(file.path);
    const auto absolute = QString::fromUtf8((*torrent->absoluteFilePaths)[index]);
    const QJsonObject row{{QStringLiteral("Index"), file.index}, {QStringLiteral("Size"), static_cast<qint64>(file.bytes)},
        {QStringLiteral("Downloaded"), static_cast<qint64>(progress.downloaded)},
        {QStringLiteral("Name"), QFileInfo(relative).fileName()}, {QStringLiteral("RelativePath"), relative},
        {QStringLiteral("DataPath"), absolute}, {QStringLiteral("IsPad"), file.padding},
        {QStringLiteral("IsSkipped"), file.skipped}, {QStringLiteral("Priority"), progress.priority}};
    if (!appendJsonRow(files, row)) { return {503, "The file reply exceeds the Simple API size limit."}; }
  }
  return {200, std::move(files) + ']', true};
}

} // namespace biglybtc::app
