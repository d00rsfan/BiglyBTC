// SPDX-License-Identifier: GPL-2.0-or-later
#include "local_rss_publisher.hpp"
#include "biglybtc/application_settings.hpp"
#include "biglybtc/rss_publication_settings.hpp"
#include "category_store.hpp"
#include "saved_web_route.hpp"
#include "biglybtc/saved_categories.hpp"
#include "biglybtc/torrent_intake_options.hpp"
#include "biglybtc/torrent_layout.hpp"
#include "original_identity_digest.hpp"
#include "original_tag_names.hpp"
#include "saved_download_tags_view.hpp"
#include "torrent_state.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QTimeZone>
#include <QTimer>
#include <QUrl>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <algorithm>
#include <map>
#include <set>

namespace biglybtc::app {
namespace {

constexpr auto Html = "text/html; charset=UTF-8";
constexpr auto Rss = "application/rss+xml; charset=UTF-8";
constexpr auto Vuze = "http://www.vuze.com";
constexpr auto Atom = "http://www.w3.org/2005/Atom";
constexpr auto Media = "http://search.yahoo.com/mrss/";
constexpr qsizetype MaxRequest = 8192;
constexpr qsizetype MaxResponse = 8 * 1024 * 1024;

QByteArray base32(std::string_view bytes) {
  constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
  unsigned buffer = 0;
  unsigned bits = 0;
  QByteArray encoded;
  for (const unsigned char byte : bytes) {
    buffer = (buffer << 8) | byte;
    bits += 8;
    while (bits >= 5) {
      bits -= 5;
      encoded += alphabet[(buffer >> bits) & 31];
    }
  }
  if (bits) { encoded += alphabet[(buffer << (5 - bits)) & 31]; }
  return encoded;
}

QString feedDate(qint64 milliseconds) {
  if(milliseconds<=0){return {};}
  const auto date = QDateTime::fromMSecsSinceEpoch(milliseconds, QTimeZone::utc());
  return date.date().year() >= 1970 && date.date().year() <= 9999 ? date.toString(Qt::RFC2822Date) : QString{};
}

QString xmlText(const QString& value) {
  QString clean;
  clean.reserve(value.size());
  for (qsizetype pos=0; pos<value.size(); ++pos) {
    const auto c=value[pos];
    const auto code=c.unicode();
    if (c.isHighSurrogate()&&pos+1<value.size()&&value[pos+1].isLowSurrogate()) {
      clean+=c;
      clean+=value[++pos];
    } else if (code==9||code==10||code==13||(code>=0x20&&code<=0xd7ff)||(code>=0xe000&&code<=0xfffd)) {
      clean+=c;
    }
  }
  return clean;
}

bool publicUrl(const QUrl& url,bool tracker=false) {
  if(!url.isValid()||!url.userInfo().isNull()||url.port()==0){return false;}
  auto host=url.host().toLower();
  if(host.endsWith(u'.')){host.chop(1);}
  if(host.isEmpty()||search::isI2pWebHost(host)||host.endsWith(u".onion")){return false;}
  return url.scheme()==u"http"||url.scheme()==u"https"
      ||(tracker&&((url.scheme()==u"udp"&&url.port()>0)||url.scheme()==u"ws"||url.scheme()==u"wss"));
}

QString resultLink(const QJsonObject& values) {
  for (const auto* key : {"dbl","dl"}) {
    const auto value=values.value(QLatin1String(key)).toString();
    if (value.isEmpty()||value.size()>4096) { continue; }
    const QUrl link(value,QUrl::StrictMode);
    if (!link.isValid()||!link.userInfo().isEmpty()) { continue; }
    if (link.scheme()==u"magnet"||publicUrl(link)) {
      return link.toString(QUrl::FullyEncoded);
    }
  }
  return {};
}

QByteArray subscriptionFeed(const search::SubscriptionSavedRow& row, const search::SubscriptionResults& results,
    const QString& uri,std::stop_token stop) {
  QByteArray body;
  QXmlStreamWriter xml(&body);
  xml.writeStartDocument();
  xml.writeStartElement(QStringLiteral("rss"));
  xml.writeAttribute(QStringLiteral("version"), QStringLiteral("2.0"));
  xml.writeNamespace(QLatin1String(Vuze), QStringLiteral("vuze"));
  xml.writeNamespace(QLatin1String(Atom), QStringLiteral("atom"));
  xml.writeStartElement(QStringLiteral("channel"));
  xml.writeTextElement(QStringLiteral("title"), QStringLiteral("BiglyBT Subscription: ") + xmlText(row.name));
  xml.writeTextElement(QStringLiteral("link"), QStringLiteral("https://www.biglybt.com/"));
  xml.writeTextElement(QStringLiteral("description"), QStringLiteral("BiglyBT RSS Feed for subscription ") + xmlText(row.name));
  xml.writeEmptyElement(QLatin1String(Atom), QStringLiteral("link"));
  xml.writeAttribute(QStringLiteral("href"), uri);
  xml.writeAttribute(QStringLiteral("rel"), QStringLiteral("self"));
  xml.writeAttribute(QStringLiteral("type"), QStringLiteral("application/rss+xml"));

  for (const auto& result : results.rows) {
    if(stop.stop_requested()){return {};}
    if (result.deleted) { continue; }
    const auto values = QJsonDocument::fromJson(QByteArray::fromStdString(result.json)).object();
    const auto title = xmlText(values.value(QStringLiteral("n")).toString());
    if (title.isEmpty()) { continue; }
    xml.writeStartElement(QStringLiteral("item"));
    xml.writeTextElement(QStringLiteral("title"), title);
    xml.writeStartElement(QStringLiteral("guid"));
    xml.writeAttribute(QStringLiteral("isPermaLink"), QStringLiteral("false"));
    xml.writeCharacters(QString::fromLatin1(base32(result.key)));
    xml.writeEndElement();
    bool dated = false;
    const auto timestamp = values.value(QStringLiteral("ts")).toString().toLongLong(&dated);
    if (dated) {
      const auto date = feedDate(timestamp);
      if (!date.isEmpty()) { xml.writeTextElement(QStringLiteral("pubDate"), date); }
    }
    const auto link = resultLink(values);
    if (!link.isEmpty()) {
      xml.writeTextElement(QStringLiteral("link"), link);
      xml.writeTextElement(QLatin1String(Vuze), QStringLiteral("downloadurl"), link);
    }
    const auto field = [&](const char* key, const char* element) {
      bool valid = false;
      const auto number = values.value(QLatin1String(key)).toString().toLongLong(&valid);
      if (valid && number >= 0) { xml.writeTextElement(QLatin1String(Vuze), QLatin1String(element), QString::number(number)); }
    };
    field("lb", "size");
    field("s", "seeds");
    field("p", "peers");
    xml.writeEndElement();
    if (body.size() > MaxResponse || xml.hasError()) { return {}; }
  }
  xml.writeEndDocument();
  return xml.hasError() ? QByteArray{} : std::move(body);
}

QJsonValue rssJsonScalar(const QString& value) {
  if (value.compare(u"true", Qt::CaseInsensitive) == 0) { return true; }
  if (value.compare(u"false", Qt::CaseInsensitive) == 0) { return false; }
  const auto decimal = QStringView(value).startsWith(u'-') ? QStringView(value).sliced(1) : QStringView(value);
  if (decimal.isEmpty() || decimal.front() < u'0' || decimal.front() > u'9'
      || !std::ranges::all_of(decimal, [](QChar c) { return (c >= u'0' && c <= u'9') || c == u'.' || c == u'e' || c == u'E' || c == u'-'; })) {
    return value;
  }
  bool ok = false;
  if (decimal.contains(u'.')) {
    const auto number = value.toDouble(&ok);
    if (ok) { return number; }
  } else {
    const auto number = value.toLongLong(&ok);
    if (ok) { return QJsonValue(number); }
  }
  return value;
}

QJsonValue readRssJsonElement(QXmlStreamReader& xml,std::stop_token stop) {
  QJsonObject object;
  for (const auto& ns : xml.namespaceDeclarations()) {
    const auto prefix = ns.prefix();
    const auto name = prefix.isEmpty() ? QStringLiteral("xmlns") : QStringLiteral("xmlns:") + prefix.toString();
    object.insert(name, ns.namespaceUri().toString());
  }
  for (const auto& attr : xml.attributes()) {
    object.insert(attr.qualifiedName().toString(), rssJsonScalar(attr.value().toString()));
  }
  QString text;
  std::map<QString,QJsonArray> children;
  while (!xml.atEnd()) {
    if(stop.stop_requested()){return QJsonValue::Undefined;}
    xml.readNext();
    if (xml.isEndElement()) { break; }
    if (xml.isCharacters()) { text += xml.text(); }
    if (xml.isStartElement()) {
      const auto name=xml.qualifiedName().toString();
      auto child=readRssJsonElement(xml,stop);
      if(!child.isUndefined()){children[name].append(std::move(child));}
    }
  }
  for(auto& [name,list]:children){
    const auto attribute=object.value(name);
    if(!attribute.isUndefined()){list.prepend(attribute);}
    object.insert(name,list.size()==1?QJsonValue(list.first()):QJsonValue(std::move(list)));
  }
  if (object.isEmpty()) { return text.isEmpty() ? QJsonValue(QJsonValue::Undefined) : rssJsonScalar(text); }
  if (!text.trimmed().isEmpty()) { object.insert(QStringLiteral("content"), rssJsonScalar(text)); }
  return object;
}

QByteArray feedAsJson(const QByteArray& body,std::stop_token stop) {
  // Convert only RSS built by this publisher. The Java converter retains
  // element names, attributes and typed scalar text and always lists items.
  QXmlStreamReader xml(body);
  if (!xml.readNextStartElement() || xml.name() != u"rss") { return {}; }
  auto rss = readRssJsonElement(xml,stop).toObject();
  if (xml.hasError() || stop.stop_requested() || rss.isEmpty()) { return {}; }
  auto channel = rss.value(QStringLiteral("channel")).toObject();
  const auto item = channel.value(QStringLiteral("item"));
  if (item.isObject()) { channel.insert(QStringLiteral("item"), QJsonArray{item}); }
  rss.insert(QStringLiteral("channel"), std::move(channel));
  return QJsonDocument(QJsonObject{{QStringLiteral("xml-converter"), QStringLiteral("BiglyBT")},
      {QStringLiteral("rss"), std::move(rss)}}).toJson(QJsonDocument::Compact);
}

bool requestsRssJson(QByteArrayView target) {
  const auto start = target.indexOf('?');
  if (start < 0) { return false; }
  const auto query = target.sliced(start + 1);
  return std::ranges::any_of(QByteArray(query).split('&'), [](const QByteArray& arg) { return arg == "format=json"; });
}

std::optional<std::int64_t> savedNumber(const core::Document& document, std::string_view key, std::optional<std::int64_t> fallback) {
  const auto* node = document.find(key);
  if (!node) { return fallback; }
  if (node->type != core::Node::Type::Integer) { return std::nullopt; }
  return node->integer;
}

std::optional<std::string_view> savedText(const core::Document& document, const char* key, std::optional<std::string_view> fallback) {
  const auto* node = document.find(key);
  if (!node) { return fallback; }
  if (node->type != core::Node::Type::Bytes) { return std::nullopt; }
  return node->bytes;
}

struct LibraryGroup {
  QByteArray key;
  QString name;
  std::optional<core::SavedCategoryKind> categoryKind;
  std::string category;
  std::vector<core::TorrentHash> members;
};

std::optional<core::SavedCategories> categories(const storage::ProfileLease& lease) {
  if(storage::hasPendingCategoryDeletion(lease)){return std::nullopt;}
  const auto config = storage::ConfigFile::load(lease, "categories.config");
  if (!config) {
    if (config.error().code == storage::ErrorCode::Missing) { return core::SavedCategories{}; }
    return std::nullopt;
  }
  if (config->recoverySource() != storage::RecoverySource::Primary) { return std::nullopt; }
  auto values = core::readSavedCategories(config->document().originalBytes());
  if (!values) { return std::nullopt; }
  return std::move(*values);
}

std::optional<std::vector<LibraryGroup>> libraryGroups(const storage::ProfileLease& lease, bool tags) {
  std::vector<LibraryGroup> groups;
  if (tags) {
    auto source = storage::readSavedDownloadTagsView(lease);
    if (!source || (source->recoverySource && source->recoverySource != storage::RecoverySource::Primary)) { return std::nullopt; }
    if (!source->snapshot) { return groups; }
    for (auto& tag : source->snapshot->tags) {
      if (!tag.rssEnabled || !tag.id || tag.duplicateId || !tag.rawName || tag.membersMalformed) { continue; }
      groups.push_back({"3-" + QByteArray::number(*tag.id), ui::originalTagDisplayName(QString::fromStdString(*tag.rawName)),
          std::nullopt, {}, std::move(tag.uniqueHashes)});
    }
  } else {
    const auto source = categories(lease);
    if (!source) { return std::nullopt; }
    for (const auto& category : source->categories) {
      if (!category.rssEnabled || category.name.empty()) { continue; }
      auto name = QString::fromStdString(category.name);
      if (category.kind == core::SavedCategoryKind::All) { name = QCoreApplication::translate("LocalRssPublisher", "All"); }
      if (category.kind == core::SavedCategoryKind::Uncategorized) {
        name = QCoreApplication::translate("LocalRssPublisher", "Uncategorized");
      }
      groups.push_back({QUrl::toPercentEncoding(QString::fromStdString(category.name)), std::move(name),
          category.kind, category.name, {}});
    }
  }
  std::ranges::stable_sort(groups, {}, &LibraryGroup::name);
  return groups;
}

bool publicState(const core::Node& attributes) {
  const auto* networks = attributes.find("networks");
  return networks && networks->type == core::Node::Type::List && networks->children.size() == 1
      && networks->children.front().type == core::Node::Type::Bytes && networks->children.front().bytes == "Public";
}

struct Thumbnail {
  QByteArrayView body;
  const char* type;
};

std::optional<Thumbnail> savedThumbnail(const core::Document& state) {
  const auto* props=state.find("azureus_properties");
  const auto* content=props?props->find("Content"):nullptr;
  const auto* image=content?content->find("Thumbnail"):nullptr;
  if(!image||image->type!=core::Node::Type::Bytes||image->bytes.size()>static_cast<std::size_t>(MaxResponse)){return std::nullopt;}
  const QByteArrayView bytes(image->bytes.data(),static_cast<qsizetype>(image->bytes.size()));
  if(bytes.startsWith(QByteArrayView("\x89PNG\r\n\x1a\n",8))){return Thumbnail{bytes,"image/png"};}
  if(bytes.startsWith(QByteArrayView("\xff\xd8\xff",3))){return Thumbnail{bytes,"image/jpeg"};}
  if(bytes.startsWith("GIF87a")||bytes.startsWith("GIF89a")){return Thumbnail{bytes,"image/gif"};}
  return std::nullopt;
}

QByteArray encodeMetainfoString(std::string_view value) {
  return QByteArray::number(value.size())+':'+QByteArray(value.data(),static_cast<qsizetype>(value.size()));
}

QByteArray encodeMetainfoUrl(const core::Node& entry,bool tracker) {
  if(entry.type!=core::Node::Type::Bytes||entry.bytes.size()>4096){return {};}
  const QByteArrayView bytes(entry.bytes.data(),static_cast<qsizetype>(entry.bytes.size()));
  const auto text=QString::fromUtf8(bytes);
  if(text.toUtf8()!=bytes||!publicUrl(QUrl(text,QUrl::StrictMode),tracker)){return {};}
  return encodeMetainfoString(entry.bytes);
}

std::optional<QByteArray> encodeMetainfoWebSeeds(const core::Node* field,bool allowScalar,qsizetype limit) {
  if(!field){return QByteArray{};}
  if(field->type!=core::Node::Type::List){
    auto encoded=allowScalar?encodeMetainfoUrl(*field,false):QByteArray{};
    if(!encoded.isEmpty()&&encoded.size()>limit){return std::nullopt;}
    return encoded;
  }
  QByteArray entries="l";
  for(const auto& entry:field->children){
    auto encoded=encodeMetainfoUrl(entry,false);
    if(encoded.isEmpty()){continue;}
    if(entries.size()+encoded.size()+1>limit){return std::nullopt;}
    entries+=encoded;
  }
  return entries.size()==1?QByteArray{}:entries+'e';
}

QByteArray publicMetainfo(const core::Document& state) {
  const auto info=storage::originalTorrentInfoSubject(state);
  if(!info){return {};}
  const QByteArrayView infoBytes(info->data(),static_cast<qsizetype>(info->size()));
  const auto infoKey=encodeMetainfoString("info");
  QByteArray result="d";
  qsizetype reserved=infoKey.size()+infoBytes.size()+1;
  if(result.size()+reserved>MaxResponse){return {};}
  const auto fieldLimit=[&](qsizetype keySize){return MaxResponse-reserved-result.size()-keySize;};
  const auto appendField=[&](const QByteArray& key,QByteArrayView value){
    if(value.isEmpty()){return true;}
    if(value.size()>fieldLimit(key.size())){return false;}
    result+=key;
    result.append(value.data(),value.size());
    return true;
  };
  const auto appendSeeds=[&](std::string_view name,bool allowScalar){
    const auto key=encodeMetainfoString(name);
    auto value=encodeMetainfoWebSeeds(state.find(name),allowScalar,fieldLimit(key.size()));
    return value&&appendField(key,*value);
  };
  const auto announceKey=encodeMetainfoString("announce");
  const auto tiersKey=encodeMetainfoString("announce-list");
  const auto* primary=state.find("announce");
  QByteArray announce=primary?encodeMetainfoUrl(*primary,true):QByteArray{};
  QByteArray tiers="l";
  const auto* trackers=state.find("announce-list");
  if(trackers&&trackers->type==core::Node::Type::List){
    for(const auto& tier:trackers->children){
      if(tier.type!=core::Node::Type::List){continue;}
      bool started=false;
      for(const auto& entry:tier.children){
        auto encoded=encodeMetainfoUrl(entry,true);
        if(encoded.isEmpty()){continue;}
        if(announce.isEmpty()){announce=encoded;}
        const auto announceBytes=announceKey.size()+announce.size();
        const auto framing=started?2:3; // Open this tier if needed and reserve both closing markers.
        if(tiers.size()+encoded.size()+framing>fieldLimit(tiersKey.size())-announceBytes){return {};}
        if(!started){tiers+='l';started=true;}
        tiers+=encoded;
      }
      if(started){tiers+='e';}
    }
  }
  if(tiers.size()>1){tiers+='e';}else{tiers.clear();}
  if(!appendField(announceKey,announce)||!appendField(tiersKey,tiers)||!appendSeeds("httpseeds",false)){return {};}
  // Retain standard wire metadata and the exact hashed info bytes. The
  // whole active-state file includes attributes, paths and resume data.
  reserved=1;
  if(!appendField(infoKey,infoBytes)){return {};}
  if(const auto* pieceLayers=state.find("piece layers")){
    const auto key=encodeMetainfoString("piece layers");
    const auto size=static_cast<qsizetype>(pieceLayers->end-pieceLayers->begin);
    if(size>fieldLimit(key.size())){return {};}
    auto encoded=core::encodeValue(*pieceLayers);
    if(!encoded||!appendField(key,QByteArrayView(encoded->data(),static_cast<qsizetype>(encoded->size())))){return {};}
  }
  if(!appendSeeds("url-list",true)){return {};}
  result+='e';
  return result;
}

struct LibraryFeedItem {
  QString name, hash, magnet;
  qint64 added, bytes;
  bool thumbnail;
};

std::optional<std::vector<LibraryFeedItem>> libraryItems(const storage::ProfileLease& lease, const LibraryGroup& group,
    bool includeLowNoise,std::stop_token stop,std::optional<core::Document>* assetState=nullptr) {
  const auto inventory = storage::ConfigFile::load(lease, "downloads.config");
  if (!inventory) {
    if(inventory.error().code==storage::ErrorCode::Missing){return std::vector<LibraryFeedItem>{};}
    return std::nullopt;
  }
  if (inventory->recoverySource() != storage::RecoverySource::Primary) { return std::nullopt; }
  const auto library = core::readLibrary(inventory->document());
  if (!library || !library->issues.empty()) { return std::nullopt; }
  std::vector<LibraryFeedItem> items;
  if (library->downloads.empty()) { return items; }
  const auto store = storage::TorrentStateStore::open(lease);
  if (!store) { return std::nullopt; }
  std::set<std::string> assignedCategories;
  if (group.categoryKind == core::SavedCategoryKind::Uncategorized) {
    const auto current = categories(lease);
    if (!current) { return std::nullopt; }
    for (const auto& category : current->categories) {
      if (category.kind == core::SavedCategoryKind::User) { assignedCategories.insert(category.name); }
    }
  }
  std::set<std::string> members;
  for (const auto& hash : group.members) { members.insert(hash.hex()); }
  std::map<std::string, unsigned> inventoryCounts;
  for (const auto& row : library->downloads) {
    if (row.hash) { ++inventoryCounts[row.hash->hex()]; }
  }
  const QDeadlineTimer deadline(2500);
  for (const auto& row : library->downloads) {
    if (stop.stop_requested() || deadline.hasExpired() || items.size() >= 4096) { return std::nullopt; }
    if (!row.hash || !row.persistent) { continue; }
    const auto key = row.hash->hex();
    if (inventoryCounts.at(key) != 1 || (!group.categoryKind && !members.contains(key))) { continue; }
    const auto state = store->loadAttributes(lease, *row.hash);
    if (!state || state->recoveredBackup()) { continue; }
    const auto& document = state->document();
    const auto* attributes = document.find("attributes");
    const auto* info = document.find("info");
    if (!attributes || !publicState(*attributes) || !info || !storage::isPublicOriginalTorrentInfo(*info)) { continue; }
    const auto* flags = attributes->find("flags");
    if (flags && (flags->type != core::Node::Type::Integer || (flags->integer & core::OriginalMetadataDownloadFlag)
        || (!includeLowNoise && (flags->integer & core::OriginalLowNoiseDownloadFlag)))) { continue; }
    const auto* category = attributes->find("category");
    if (category && category->type != core::Node::Type::Bytes) { continue; }
    if (group.categoryKind == core::SavedCategoryKind::User && (!category || category->bytes != group.category)) { continue; }
    if (group.categoryKind == core::SavedCategoryKind::Uncategorized && category && assignedCategories.contains(std::string(category->bytes))) { continue; }
    const auto identity = storage::digestOriginalTorrentIdentity(document);
    if (!identity || !storage::validateOriginalTorrentKey(*identity,*row.hash,true)) { continue; }
    const auto layout = compat::originalLayout(document);
    if (!layout) { continue; }
    const auto* display = attributes->find("displayname");
    const auto name = display && display->type == core::Node::Type::Bytes && !display->bytes.empty()
        ? QString::fromUtf8(display->bytes.data(), static_cast<qsizetype>(display->bytes.size())) : QString::fromStdString(layout->name);
    const auto selected = identity->originalKey.bytes();
    const auto hash = base32({reinterpret_cast<const char*>(selected.data()), selected.size()});
    QByteArray magnet = "magnet:?xt=urn:btih:" + hash;
    if (identity->selected == storage::OriginalSelectedHash::V2) {
      const auto& v2 = *identity->full.v2;
      magnet = "magnet:?xt=urn:btmh:1220" + QByteArray(reinterpret_cast<const char*>(v2.data()), v2.size()).toHex();
    }
    const auto* params = attributes->find("parameters");
    const auto* added = params ? params->find("stats.download.added.time") : nullptr;
    items.push_back({name, QString::fromLatin1(hash), QString::fromLatin1(magnet + "&dn=" + QUrl::toPercentEncoding(name)),
        added && added->type == core::Node::Type::Integer ? added->integer : 0, layout->bytes,
        !group.categoryKind&&savedThumbnail(document).has_value()});
    if(assetState){*assetState=document;break;}
  }
  std::ranges::stable_sort(items, std::greater{}, &LibraryFeedItem::added);
  return items;
}

QString tagAssetUrl(quint16 port,bool thumbnail,const QString& hash) {
  return QStringLiteral("http://127.0.0.1:%1/tags/%2?hash=%3").arg(port)
      .arg(thumbnail?QStringLiteral("GetThumbnail"):QStringLiteral("GetTorrent"),hash);
}

QByteArray libraryFeed(const LibraryGroup& group,const std::vector<LibraryFeedItem>& items,quint16 port) {
  QByteArray body;
  QXmlStreamWriter xml(&body);
  xml.writeStartDocument();
  xml.writeStartElement(QStringLiteral("rss"));
  xml.writeAttribute(QStringLiteral("version"), QStringLiteral("2.0"));
  xml.writeNamespace(QLatin1String(Vuze), QStringLiteral("vuze"));
  if(!group.categoryKind){xml.writeNamespace(QLatin1String(Media),QStringLiteral("media"));}
  xml.writeStartElement(QStringLiteral("channel"));
  xml.writeTextElement(QStringLiteral("title"), xmlText(group.name));
  xml.writeTextElement(QStringLiteral("link"), QStringLiteral("https://www.biglybt.com/"));
  xml.writeTextElement(QStringLiteral("description"), xmlText(group.name));
  for (const auto& item : items) {
    xml.writeStartElement(QStringLiteral("item"));
    xml.writeTextElement(QStringLiteral("title"), xmlText(item.name));
    xml.writeStartElement(QStringLiteral("guid"));
    xml.writeAttribute(QStringLiteral("isPermaLink"), QStringLiteral("false"));
    xml.writeCharacters(item.hash);
    xml.writeEndElement();
    auto magnet=item.magnet;
    if(!group.categoryKind){
      magnet+=QStringLiteral("&fl=")+QString::fromLatin1(QUrl::toPercentEncoding(tagAssetUrl(port,false,item.hash)));
    }
    xml.writeTextElement(QStringLiteral("link"), magnet);
    if (const auto date = feedDate(item.added); !date.isEmpty()) { xml.writeTextElement(QStringLiteral("pubDate"), date); }
    xml.writeTextElement(QLatin1String(Vuze), QStringLiteral("size"), QString::number(item.bytes));
    xml.writeTextElement(QLatin1String(Vuze), QStringLiteral("assethash"), item.hash);
    xml.writeTextElement(QLatin1String(Vuze), QStringLiteral("downloadurl"), magnet);
    if(item.thumbnail){
      xml.writeEmptyElement(QLatin1String(Media),QStringLiteral("thumbnail"));
      xml.writeAttribute(QStringLiteral("url"),tagAssetUrl(port,true,item.hash));
    }
    xml.writeEndElement();
    if (body.size() > MaxResponse || xml.hasError()) { return {}; }
  }
  xml.writeEndDocument();
  return xml.hasError() ? QByteArray{} : std::move(body);
}

} // namespace

std::expected<LocalRssSettings, storage::Error> readLocalRssSettings(const storage::ProfileLease& lease) {
  using Code = storage::ErrorCode;
  const auto config = storage::ConfigFile::load(lease, "biglybt.config");
  if (!config) {
    if (config.error().code == Code::Missing) { return LocalRssSettings{}; }
    return std::unexpected(config.error());
  }
  if (config->recoverySource() != storage::RecoverySource::Primary) {
    return std::unexpected(storage::Error{Code::Conflict, "RSS publishing requires the current primary configuration"});
  }
  const auto& doc = config->document();
  using enum core::SettingId;
  const auto inherited=core::rssPublicationDefaults(doc);
  const auto enabled = savedNumber(doc, core::applicationSetting(RssPublishingEnabled)->key, inherited.enabled);
  const auto pluginEnabled = savedNumber(doc, "PluginInfo.azintrss.enabled", 1);
  if (enabled == 0) { return LocalRssSettings{}; }
  if (enabled == 1 && pluginEnabled == 0) {
    return std::unexpected(storage::Error{Code::Unsupported, "The saved RSS generator plugin is disabled"});
  }
  const auto port = savedNumber(doc, core::applicationSetting(RssPublishingPort)->key, inherited.port);
  const auto subscriptions = savedNumber(doc, core::applicationSetting(RssPublishSubscriptions)->key, 0);
  const auto tags = savedNumber(doc, "tagmanager.enable", 1);
  const auto lowNoise = savedNumber(doc, "Plugin.azintrss.rss.internal.enable.low.noise", 1);
  if (enabled != 1 || pluginEnabled != 1 || !port || *port < 1 || *port > 65535 || (subscriptions != 0 && subscriptions != 1)
      || (tags != 0 && tags != 1) || (lowNoise != 0 && lowNoise != 1)) {
    return std::unexpected(storage::Error{Code::InvalidFormat, "The saved RSS publishing settings are invalid"});
  }
  const auto access = savedText(doc, "Plugin.azintrss.Access", inherited.access);
  const auto bind = savedText(doc, "Plugin.azintrss.Bind IP", "");
  const auto protocol = savedText(doc, "Plugin.azintrss.Protocol", "HTTP");
  const bool http = protocol && QLatin1StringView(protocol->data(), static_cast<qsizetype>(protocol->size())).compare(u"http", Qt::CaseInsensitive) == 0;
  if ((access != "local" && access != "all") || (bind != "" && bind != "127.0.0.1") || !http
      || savedNumber(doc, "Plugin.azintrss.Password Enable", 0) != 0) {
    return std::unexpected(storage::Error{Code::Unsupported, "RSS publishing supports local HTTP with the saved profile settings"});
  }
  return LocalRssSettings{true, subscriptions == 1, tags == 1, lowNoise == 1, static_cast<quint16>(*port)};
}

LocalRssPublisher::LocalRssPublisher(const storage::ProfileLease& lease, std::uint64_t session, Subscriptions subscriptions)
    : lease_(lease), session_(session), subscriptions_(std::move(subscriptions)) {
  server_.setProxy(QNetworkProxy::NoProxy);
  server_.setMaxPendingConnections(8);
  QObject::connect(&server_, &QTcpServer::newConnection, &server_, [this] { accept(); });
}

bool LocalRssPublisher::start(quint16 port) {
  return server_.listen(QHostAddress::LocalHost, port);
}

void LocalRssPublisher::pruneSockets(){
  std::erase_if(sockets_,[](const auto& socket){return !socket||socket->state()!=QAbstractSocket::ConnectedState;});
}

void LocalRssPublisher::poll(const LocalRssSettings& settings,std::stop_token stop) {
  loop_.processEvents(QEventLoop::AllEvents, QDeadlineTimer(5));
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  pruneSockets();
  // Generate at most one feed per turn. Socket callbacks never read profile data.
  for(auto it=sockets_.begin();it!=sockets_.end()&&!stop.stop_requested();++it){
    if(handle(**it,settings,stop)){sockets_.erase(it);break;}
  }
}

void LocalRssPublisher::accept() {
  pruneSockets();
  while (server_.hasPendingConnections()) {
    auto* socket = server_.nextPendingConnection();
    if (sockets_.size() >= 8) { delete socket; continue; }
    sockets_.push_back(socket);
    socket->setReadBufferSize(MaxRequest + 1);
    QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    QTimer::singleShot(10000, socket, [socket] { socket->abort(); });
  }
}

bool LocalRssPublisher::handle(QTcpSocket& socket,const LocalRssSettings& settings,std::stop_token stop) {
  if (socket.state() != QAbstractSocket::ConnectedState) { return false; }
  const auto bytes = socket.peek(MaxRequest + 1);
  const auto end = bytes.indexOf("\r\n\r\n");
  if (end < 0 && bytes.size() <= MaxRequest) { return false; }
  const auto lines = bytes.left(end).split('\n');
  const auto request = lines.front().trimmed().split(' ');
  const auto count = request.size();
  const bool head = count == 3 && request.front() == "HEAD";
  const auto localAddress = QByteArray("127.0.0.1:") + QByteArray::number(server_.serverPort());
  const auto localName = QByteArray("localhost:") + QByteArray::number(server_.serverPort());
  unsigned validHosts = 0;
  unsigned hostHeaders = 0;
  for (auto line = std::next(lines.begin()); line != lines.end(); ++line) {
    if (line->left(5).toLower() == "host:") {
      ++hostHeaders;
      const auto host = line->mid(5).trimmed().toLower();
      if (host == localAddress || host == localName || (server_.serverPort()==80&&(host=="localhost"||host=="127.0.0.1"))) {
        ++validHosts;
      }
    }
  }
  Reply reply{"400 Bad Request", "text/plain", {}};
  if (end >= 0 && end <= MaxRequest - 4 && count == 3 && (request[2] == "HTTP/1.1" || request[2] == "HTTP/1.0")) {
    if (validHosts != 1 || hostHeaders != 1) { reply.status = "403 Forbidden"; }
    else if (!head && request.front() != "GET") { reply.status = "405 Method Not Allowed"; }
    else {
      try {
        reply = get(request[1],settings,stop);
        if (reply.type == Rss && requestsRssJson(request[1])) {
          auto json = feedAsJson(reply.body,stop);
          reply = json.isEmpty() || json.size() > MaxResponse
              ? Reply{"503 Service Unavailable", "text/plain", {}}
              : Reply{"200 OK", "application/json; charset=UTF-8", std::move(json)};
        }
      } catch (...) { reply = {"503 Service Unavailable", "text/plain", {}}; }
    }
  }
  socket.write("HTTP/1.1 " + reply.status + "\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nContent-Type: "
      + reply.type + "\r\nContent-Length: " + QByteArray::number(reply.body.size()) + "\r\n\r\n");
  if (!head && !reply.body.isEmpty()) { socket.write(reply.body); }
  socket.disconnectFromHost();
  return true;
}

LocalRssPublisher::Reply LocalRssPublisher::get(QByteArrayView target,const LocalRssSettings& settings,std::stop_token stop) {
  const Reply missing{"404 Not Found", "text/plain", {}};
  const Reply unavailable{"503 Service Unavailable", "text/plain", {}};
  if (stop.stop_requested()) { return unavailable; }
  if(settings.tagFeeds){
    constexpr QByteArrayView torrent("/tags/GetTorrent?hash=");
    constexpr QByteArrayView thumbnail("/tags/GetThumbnail?hash=");
    if(target.startsWith(torrent)){return getTagAsset(target.sliced(torrent.size()),false,settings,stop);}
    if(target.startsWith(thumbnail)){return getTagAsset(target.sliced(thumbnail.size()),true,settings,stop);}
  }
  const auto query = target.indexOf('?');
  if (query >= 0) { target = target.first(query); }
  if (target == "/") {
    QByteArray listing = "<!doctype html><title>BiglyBT Feeds</title><ul>";
    const auto categories = libraryGroups(lease_, false);
    if (categories && !categories->empty()) { listing += "<li><a href=\"/categories\">Categories</a></li>"; }
    if (settings.subscriptionFeeds) { listing += "<li><a href=\"/subscriptions\">Subscriptions</a></li>"; }
    if (settings.tagFeeds) {
      const auto tags = libraryGroups(lease_, true);
      if (tags && !tags->empty()) { listing += "<li><a href=\"/tags\">Tags</a></li>"; }
    }
    return {"200 OK", Html, std::move(listing) + "</ul>"};
  }
  if (target == "/categories" || target.startsWith("/categories/")) { return getLibraryFeed(target,false,settings,stop); }
  if (settings.tagFeeds && (target == "/tags" || target.startsWith("/tags/"))) { return getLibraryFeed(target,true,settings,stop); }
  constexpr QByteArrayView prefix("/subscriptions/");
  const bool index = target == "/subscriptions" || target == prefix;
  if (!settings.subscriptionFeeds || (!index && !(target.startsWith(prefix) && target.size() == prefix.size() + 16))) { return missing; }
  auto& service = subscriptions_();
  const auto catalog = service.catalog(lease_, session_);
  if (!catalog) { return unavailable; }
  QByteArray listing = "<!doctype html><title>BiglyBT Subscription Feeds</title><ul>";
  for (const auto& row : *catalog) {
    if (stop.stop_requested()) { return unavailable; }
    if (!row.subscribed || row.issue || row.anonymous || row.searchTemplate || row.selected.shortId.size() != 10
        || row.downloadNetwork == search::detail::SubscriptionDownloadNetwork::I2p) { continue; }
    const QByteArray id = search::subscriptionId(row.selected.shortId).toLatin1();
    if (index) {
      listing += "<li><a href=\"/subscriptions/" + id + "\">" + row.name.toHtmlEscaped().toUtf8() + "</a></li>";
      if (listing.size() > MaxResponse) { return unavailable; }
    } else if (target.sliced(prefix.size()) == id) {
      const auto results = service.results(lease_, session_, row.selected);
      if (!results) { return unavailable; }
      const auto uri = QStringLiteral("http://127.0.0.1:%1/subscriptions/%2")
          .arg(server_.serverPort()).arg(QString::fromLatin1(id));
      auto body = subscriptionFeed(row,*results,uri,stop);
      if (body.isEmpty()) { return unavailable; }
      return {"200 OK", Rss, std::move(body)};
    }
  }
  if (index) { return {"200 OK", Html, std::move(listing) + "</ul>"}; }
  return missing;
}

LocalRssPublisher::Reply LocalRssPublisher::getLibraryFeed(QByteArrayView target, bool tags,const LocalRssSettings& settings,std::stop_token stop) {
  const Reply missing{"404 Not Found", "text/plain", {}};
  const Reply unavailable{"503 Service Unavailable", "text/plain", {}};
  const auto groups = libraryGroups(lease_, tags);
  if (!groups) { return unavailable; }
  if (groups->empty()) { return missing; }
  const QByteArray prefix = tags ? "/tags" : "/categories";
  const bool index = target == prefix || target == prefix + '/';
  if (index) {
    QByteArray listing = tags ? "<!doctype html><title>BiglyBT Tag Feeds</title><ul>"
                              : "<!doctype html><title>BiglyBT Category Feeds</title><ul>";
    for (const auto& group : *groups) {
      listing += "<li><a href=\"" + prefix + '/' + group.key + "\">" + group.name.toHtmlEscaped().toUtf8() + "</a></li>";
      if (listing.size() > MaxResponse) { return unavailable; }
    }
    return {"200 OK", Html, std::move(listing) + "</ul>"};
  }
  const auto encoded = QByteArray(target.sliced(prefix.size() + 1));
  const auto selected = std::ranges::find_if(*groups, [&](const auto& group) {
    if (tags) { return group.key == encoded; }
    return QByteArray::fromPercentEncoding(group.key) == QByteArray::fromPercentEncoding(QByteArray(encoded).replace('+',' '));
  });
  if (selected == groups->end()) { return missing; }
  const auto items = libraryItems(lease_,*selected,!tags||settings.lowNoise,stop);
  if (!items) { return unavailable; }
  auto body = libraryFeed(*selected,*items,server_.serverPort());
  if (body.isEmpty()) { return unavailable; }
  return {"200 OK", Rss, std::move(body)};
}

LocalRssPublisher::Reply LocalRssPublisher::getTagAsset(QByteArrayView hash,bool thumbnail,
    const LocalRssSettings& settings,std::stop_token stop) {
  const Reply missing{"404 Not Found","text/plain",{}};
  const Reply unavailable{"503 Service Unavailable","text/plain",{}};
  if(hash.size()!=32){return missing;}
  const auto groups=libraryGroups(lease_,true);
  if(!groups){return unavailable;}
  for(const auto& group:*groups){
    if(stop.stop_requested()){return unavailable;}
    const auto member=std::ranges::find_if(group.members,[&](const auto& key){
      const auto bytes=key.bytes();
      return base32({reinterpret_cast<const char*>(bytes.data()),bytes.size()})==hash;
    });
    if(member==group.members.end()){continue;}
    const LibraryGroup subject{{},{},std::nullopt,{}, {*member}};
    std::optional<core::Document> state;
    const auto items=libraryItems(lease_,subject,settings.lowNoise,stop,&state);
    if(!items){return unavailable;}
    if(!state){return missing;}
    if(thumbnail){
      const auto image=savedThumbnail(*state);
      if(!image){return missing;}
      return {"200 OK",image->type,QByteArray(image->body)};
    }
    auto torrent=publicMetainfo(*state);
    if(torrent.isEmpty()){return unavailable;}
    return {"200 OK","application/x-bittorrent",std::move(torrent)};
  }
  return missing;
}

} // namespace biglybtc::app
