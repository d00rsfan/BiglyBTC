// SPDX-License-Identifier: GPL-2.0-or-later
#include "local_tunnel.hpp"

#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QUrlQuery>
#include <array>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

namespace biglybtc::pairing {
namespace {
using namespace std::chrono_literals;
constexpr qsizetype MaximumBody = 256 * 1024;
constexpr qsizetype MaximumReply = 1024 * 1024;
constexpr std::size_t MaximumTunnels = 10;
constexpr auto TunnelLifetime = 5min;
constexpr QByteArrayView Alphabet("ABCDEFGHIJKLMNOPQRSTUVWXYZ234567");
const QString TunnelPath = QStringLiteral("/pairing/tunnel/");

QByteArray base32(std::span<const unsigned char> bytes) {
  unsigned accumulator = 0, count = 0;
  QByteArray result;
  for (const auto byte : bytes) {
    accumulator = (accumulator << 8) | byte;
    count += 8;
    while (count >= 5) {
      count -= 5;
      result += Alphabet[(accumulator >> count) & 31U];
    }
  }
  if (count) { result += Alphabet[(accumulator << (5 - count)) & 31U]; }
  return result;
}

std::optional<QByteArray> parseBase32(QStringView text, qsizetype maximum) {
  if (text.empty() || text.size() > (maximum * 8 + 4) / 5) { return {}; }
  unsigned accumulator = 0, count = 0;
  QByteArray bytes;
  for (const auto character : text) {
    if (character.unicode() > 127) { return {}; }
    const auto found = Alphabet.indexOf(character.toLatin1());
    if (found < 0) { return {}; }
    accumulator = (accumulator << 5) | static_cast<unsigned>(found);
    count += 5;
    if (count >= 8) {
      count -= 8;
      bytes += static_cast<char>(accumulator >> count);
    }
  }
  if (bytes.isEmpty() || count >= 5 || (accumulator & ((1U << count) - 1U))) { return {}; }
  return bytes;
}

std::span<const unsigned char> octets(QByteArrayView bytes) {
  return {reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<std::size_t>(bytes.size())};
}

bool matches(QByteArrayView value, QByteArrayView expected) {
  return value.size() == expected.size() && !expected.empty() &&
      CRYPTO_memcmp(value.data(), expected.data(), static_cast<std::size_t>(expected.size())) == 0;
}

TunnelReply json(QJsonObject fields) {
  return {200, QJsonDocument(QJsonObject{{QStringLiteral("result"), std::move(fields)}})
      .toJson(QJsonDocument::Compact)};
}

std::optional<QByteArray> crypt(const LegacyPairingKey& key, QByteArrayView iv,
    QByteArrayView input, bool encrypt) {
  if (iv.size() != 16 || input.empty() || input.size() > (encrypt ? MaximumReply : MaximumBody) ||
      (!encrypt && input.size() % 16 != 0)) { return {}; }
  const std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> context(
      EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  if (!context || EVP_CipherInit_ex(context.get(), EVP_aes_128_cbc(), nullptr,
      key.data(), octets(iv).data(), encrypt ? 1 : 0) != 1) { return {}; }
  QByteArray bytes(input.size() + 16, Qt::Uninitialized);
  auto* output = reinterpret_cast<unsigned char*>(bytes.data());
  int written = 0, final = 0;
  if (EVP_CipherUpdate(context.get(), output, &written, octets(input).data(), static_cast<int>(input.size())) != 1 ||
      EVP_CipherFinal_ex(context.get(), output + written, &final) != 1) {
    OPENSSL_cleanse(output, static_cast<std::size_t>(bytes.size()));
    return {};
  }
  bytes.resize(written + final);
  return bytes;
}
} // namespace

struct LocalTunnel::Entry {
  std::unique_ptr<SrpServerSession> challenge;
  QString url;
  std::optional<LegacyPairingKey> key;
  Time expires;
  ~Entry() { if (key) { OPENSSL_cleanse(key->data(), key->size()); } }
};

LocalTunnel::LocalTunnel() = default;
LocalTunnel::~LocalTunnel() = default;

void LocalTunnel::configure(std::optional<TunnelCredentials> credentials) {
  if (credentials_ == credentials) { return; }
  entries_.clear();
  credentials_ = std::move(credentials);
}

TunnelReply LocalTunnel::request(QByteArrayView method, QByteArrayView target, QByteArrayView body,
    quint16 port, Time now, const Dispatch& dispatch) {
  if (!credentials_ || !dispatch || !port) { return {503}; }
  if (target.size() > 8192 || body.size() > MaximumBody) { return {400}; }
  std::erase_if(entries_, [now](const auto& item) { return now >= item.second->expires; });
  const QUrl url = QUrl::fromEncoded(target.toByteArray(), QUrl::StrictMode);
  if (!url.isValid() || !url.scheme().isEmpty() || !url.host().isEmpty() || url.hasFragment() ||
      !url.path().startsWith(TunnelPath)) { return {400}; }
  const auto path = url.path().mid(TunnelPath.size());
  const auto query = QUrlQuery(url).queryItems(QUrl::FullyDecoded);
  QMap<QString, QString> fields;
  for (const auto& [name, value] : query) {
    if (fields.contains(name) || fields.size() == 3) { return {400}; }
    fields.insert(name, value);
  }

  if (path == u"create") {
    if (method != "GET" || !body.empty() || fields.size() != 2) { return {400}; }
    if (fields.value(QStringLiteral("sid")) != u"xmwebui" ||
        !matches(fields.value(QStringLiteral("ac")).toUtf8(), credentials_->accessCode)) { return {403}; }
    if (entries_.size() == MaximumTunnels) { return {429}; }
    std::array<unsigned char, 16> nonce{};
    if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) { return {503}; }
    const auto id = base32(nonce);
    auto challenge = SrpServerSession::start(credentials_->srp.verifier);
    if (!challenge || entries_.contains(id)) { return {503}; }
    auto entry = std::make_shared<Entry>();
    entry->expires = now + TunnelLifetime;
    entry->url = QStringLiteral("http://127.0.0.1:%1%2id/%3").arg(port).arg(TunnelPath, QString::fromLatin1(id));
    auto reply = json({{QStringLiteral("srp_salt"), QString::fromLatin1(base32(credentials_->srp.salt))},
        {QStringLiteral("srp_b"), QString::fromLatin1(base32(challenge->publicValue()))},
        {QStringLiteral("url"), entry->url}});
    entry->challenge = std::move(challenge);
    entries_.emplace(id, std::move(entry));
    return reply;
  }

  if (!path.startsWith(u"id/") || path.size() != 29) { return {404}; }
  const auto id = path.mid(3).toLatin1();
  const auto found = entries_.find(id);
  if (found == entries_.end()) { return {404}; }
  const auto retained = found->second;
  auto& entry = *retained;
  if (method == "GET" && body.empty() && fields.size() == 1 && fields.contains(QStringLiteral("close"))) {
    entries_.erase(found);
    return json({});
  }
  if (method == "GET" && body.empty() && fields.size() == 3) {
    if (!entry.challenge) { return {403}; }
    auto challenge = std::move(entry.challenge);
    const auto client = parseBase32(fields.value(QStringLiteral("srp_a")), 385);
    const auto iv = parseBase32(fields.value(QStringLiteral("enc_iv")), 16);
    const auto encrypted = parseBase32(fields.value(QStringLiteral("enc_data")), 4096);
    auto key = client && iv && encrypted ? challenge->finish(octets(*client)) : std::nullopt;
    if (key) {
      auto plain = crypt(*key, *iv, *encrypted, false);
      const auto request = plain ? QJsonDocument::fromJson(*plain).object() : QJsonObject{};
      const auto endpoint = request.value(QStringLiteral("endpoint")).toString();
      if (request.value(QStringLiteral("url")).toString() == entry.url &&
          (endpoint == u"/transmission/rpc" || endpoint == u"/rpc" ||
           endpoint == u"/transmission/web/transmission/rpc")) {
        entry.key = *key;
      }
      if (plain) { OPENSSL_cleanse(plain->data(), static_cast<std::size_t>(plain->size())); }
      OPENSSL_cleanse(key->data(), key->size());
    }
    if (!entry.key) { entries_.erase(found); return {403}; }
    entry.expires = now + TunnelLifetime;
    return json({{QStringLiteral("state"), QStringLiteral("activated")}});
  }

  if (method != "POST" || !fields.empty() || body.size() < 32) { return {400}; }
  if (!entry.key) { return {403}; }
  auto plain = crypt(*entry.key, body.first(16), body.sliced(16), false);
  if (!plain) { return {403}; }
  auto reply = dispatch(*plain);
  OPENSSL_cleanse(plain->data(), static_cast<std::size_t>(plain->size()));
  const auto current = entries_.find(id);
  if (current == entries_.end() || current->second != retained) { return {403}; }
  if (reply.status != 200) { return reply; }
  std::array<unsigned char, 16> iv{};
  if (RAND_bytes(iv.data(), static_cast<int>(iv.size())) != 1) { return {503}; }
  const QByteArray prefix(reinterpret_cast<const char*>(iv.data()), iv.size());
  auto encoded = crypt(*entry.key, prefix, reply.body, true);
  if (!encoded) { return {503}; }
  reply.body = prefix + std::move(*encoded);
  reply.encrypted = true;
  entry.expires = now + TunnelLifetime;
  return reply;
}

} // namespace biglybtc::pairing
