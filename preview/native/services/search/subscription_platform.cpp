// SPDX-License-Identifier: GPL-2.0-or-later
#include "subscription_platform.hpp"
#include "biglybtc/bencode.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <bit>
#include <new>

namespace biglybtc::search {
namespace {
using Error=SavedRssSourceError;
constexpr core::Limits DefinitionLimits{4*1024*1024,4*1024*1024,4096,32};
constexpr std::size_t ReplyBytes=6*1024*1024;

QString platformId(const std::array<char,10>& shortId) {
  constexpr auto alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
  QByteArray encoded;
  encoded.reserve(16);
  unsigned buffer=0,bits=0;
  for (const auto byte:shortId) {
    buffer=(buffer<<8)|static_cast<unsigned char>(byte);
    bits+=8;
    while (bits>=5) {
      bits-=5;
      encoded+=alphabet[(buffer>>bits)&31];
    }
  }
  return QString::fromLatin1(encoded);
}

std::expected<QJsonObject,Error> subscriptionRow(const QJsonArray& replies,const QString& id) {
  QJsonObject response;
  for (const auto& reply:replies) {
    const auto entry=reply.toObject();
    if (entry.value(QStringLiteral("seq-id")).toInteger(-1)!=0) { continue; }
    if (!response.isEmpty()) { return std::unexpected(Error::Malformed); }
    response=entry;
  }
  if (response.isEmpty()||response.value(QStringLiteral("type")).toString(QStringLiteral("payload"))
      .compare(QStringLiteral("payload"),Qt::CaseInsensitive)!=0) {
    return std::unexpected(Error::Unsupported);
  }

  const auto payload=response.value(QStringLiteral("payload"));
  if (payload.isObject()) {
    const auto row=payload.toObject().value(id);
    if (row.isObject()) { return row.toObject(); }
    return std::unexpected(row.isUndefined()?Error::Unsupported:Error::Malformed);
  }
  if (!payload.isArray()) { return std::unexpected(Error::Malformed); }
  const auto fields=payload.toArray();
  if (fields.size()%2) { return std::unexpected(Error::Malformed); }
  QJsonObject row;
  for (qsizetype i=0;i<fields.size();i+=2) {
    if (!fields.at(i).isString()) { return std::unexpected(Error::Malformed); }
    if (fields.at(i).toString()!=id) { continue; }
    if (!row.isEmpty()||!fields.at(i+1).isObject()) { return std::unexpected(Error::Malformed); }
    row=fields.at(i+1).toObject();
    if (row.isEmpty()) { return std::unexpected(Error::Malformed); }
  }
  if (row.isEmpty()) { return std::unexpected(Error::Unsupported); }
  return row;
}
} // namespace

I2pSubscriptionPlatformRequest makeI2pSubscriptionPlatformRequest(const std::array<char,10>& shortId) {
  const QJsonObject values{{QStringLiteral("subscription_ids"),QJsonArray{platformId(shortId)}}};
  const QJsonObject command{{QStringLiteral("seq-id"),0},{QStringLiteral("listener-id"),QStringLiteral("subscription")},
      {QStringLiteral("op-id"),QStringLiteral("get-subscriptions")},{QStringLiteral("values"),values}};
  const QJsonObject request{{QStringLiteral("azv"),QStringLiteral("4.1.0.1_B07")},
      {QStringLiteral("commands"),QJsonArray{command}}};
  return {QUrl(QStringLiteral("https://rpc.biglybt.com/rpc.php?msg=subscription:get-subscriptions")),
      QByteArrayLiteral("service=rpc&payload=")+QUrl::toPercentEncoding(
          QString::fromUtf8(QJsonDocument(request).toJson(QJsonDocument::Compact)))};
}

std::expected<I2pSubscriptionPlatformReply,SavedRssSourceError> parseI2pSubscriptionPlatformReply(
    const std::array<char,10>& shortId,std::string_view reply) try {
  if (reply.size()>ReplyBytes) { return std::unexpected(Error::Limit); }
  const auto document=QJsonDocument::fromJson(QByteArray::fromRawData(reply.data(),static_cast<qsizetype>(reply.size())));
  const auto replies=document.object().value(QStringLiteral("replies"));
  if (!replies.isArray()) { return std::unexpected(Error::Malformed); }
  const auto row=subscriptionRow(replies.toArray(),platformId(shortId));
  if (!row) { return std::unexpected(row.error()); }
  const auto base64=row->value(QStringLiteral("content")).toString().toLatin1();
  const auto decoded=QByteArray::fromBase64Encoding(base64,QByteArray::AbortOnBase64DecodingErrors);
  if (!decoded||decoded.decoded.isEmpty()) { return std::unexpected(Error::Malformed); }
  if (static_cast<std::size_t>(decoded.decoded.size())>DefinitionLimits.inputBytes) {
    return std::unexpected(Error::Limit);
  }
  const auto file=core::Document::parse(decoded.decoded.toStdString(),DefinitionLimits);
  const auto* vuze=file?file->find("vuze"):nullptr;
  const auto* components=vuze?vuze->find("components"):nullptr;
  if (!components||components->type!=core::Node::Type::List||!core::encodeValue(file->root(),DefinitionLimits)) {
    return std::unexpected(Error::Malformed);
  }
  const auto popularity=row->value(QStringLiteral("popularity")).toInteger(-1);
  const auto cached=std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(popularity));
  for (const auto& component:components->children) {
    const auto* type=component.find("type");
    if (!type||type->type!=core::Node::Type::Integer||type->integer!=16) { continue; }
    // Keep only this component when the platform sent a bundle.
    auto definition=components->children.size()==1?file->originalBytes():
        "d4:vuzed10:componentsl"+file->originalBytes().substr(component.begin,component.end-component.begin)+"eee";
    auto publication=DiscoveredSubscriptionPublication::verifyAnonymousDefinition(shortId,definition);
    if (publication) { return I2pSubscriptionPlatformReply{std::move(*publication),std::move(definition),cached<0?-1:cached}; }
  }
  return std::unexpected(Error::Malformed);
} catch (const std::bad_alloc&) { return std::unexpected(Error::Memory); }
} // namespace biglybtc::search
