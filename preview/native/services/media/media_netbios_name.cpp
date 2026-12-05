// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_netbios_name.hpp"

#include <QAbstractEventDispatcher>
#include <QNetworkDatagram>
#include <QNetworkProxy>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QThread>
#include <QtEndian>
#include <algorithm>

namespace biglybtc::media {
namespace {
using namespace std::chrono_literals;
constexpr qsizetype maximumPacket = 1024;
constexpr std::size_t maximumResults = 128;
constexpr std::size_t maximumPending = 32;
constexpr auto positiveLifetime = 5min;
constexpr auto negativeLifetime = 30s;
constexpr qsizetype headerSize = 12;
constexpr qsizetype labelSize = 34;
constexpr qsizetype recordHeaderSize = 10;
constexpr qsizetype tableEntrySize = 18;
constexpr std::uint16_t nodeStatusType = 0x21;
constexpr std::uint16_t internetClass = 1;

std::uint16_t word(QByteArrayView data, qsizetype offset) {
  return qFromBigEndian<std::uint16_t>(data.data() + offset);
}

bool label(QByteArrayView raw) {
  return raw.size() == labelSize && raw.front() == 32 && raw.back() == 0 &&
      std::ranges::all_of(raw.sliced(1, 32), [](char ch) { return ch >= 'A' && ch <= 'P'; });
}
} // namespace

QByteArray makeNetbiosNameQuery(std::uint16_t transaction) {
  QByteArray query(headerSize, '\0');
  qToBigEndian(transaction, query.data());
  qToBigEndian<std::uint16_t>(1, query.data() + 4);
  query += char(32);
  query += "CK"; // '*' in the first-level NetBIOS name encoding.
  query += QByteArray(30, 'A');
  query.append(QByteArrayView("\0\0\x21\0\1", 5));
  return query;
}

std::optional<QString> decodeNetbiosName(QByteArrayView response, std::uint16_t transaction) {
  if (response.size() < headerSize || response.size() > maximumPacket || word(response, 0) != transaction) {
    return std::nullopt;
  }
  const auto flags = word(response, 2);
  const auto questions = word(response, 4);
  if ((flags & 0xfa0f) != 0x8000 || questions > 1 || word(response, 6) != 1 ||
      word(response, 8) != 0 || word(response, 10) != 0) {
    return std::nullopt;
  }
  auto record = response.sliced(headerSize);
  if (questions == 1) {
    constexpr auto questionSize = labelSize + 4;
    const auto expected = makeNetbiosNameQuery(transaction);
    if (record.size() < questionSize || record.first(questionSize) != QByteArrayView(expected).sliced(headerSize)) {
      return std::nullopt;
    }
    record = record.sliced(questionSize);
  }
  if (questions == 1 && record.startsWith(QByteArrayView("\xc0\x0c", 2))) {
    record = record.sliced(2);
  } else {
    if (record.size() < labelSize || !label(record.first(labelSize))) {
      return std::nullopt;
    }
    record = record.sliced(labelSize);
  }
  if (record.size() <= recordHeaderSize || word(record, 0) != nodeStatusType || word(record, 2) != internetClass ||
      record.size() != recordHeaderSize + word(record, 8)) {
    return std::nullopt;
  }
  const auto table = record.sliced(recordHeaderSize);
  const auto count = static_cast<unsigned char>(table.front());
  if (count > 32 || table.size() < 1 + count * tableEntrySize + 6) {
    return std::nullopt;
  }
  if (count == 0) {
    return QString{};
  }
  auto first = table.sliced(1, 15);
  while (!first.empty() && first.back() == ' ') {
    first = first.first(first.size() - 1);
  }
  if (!std::ranges::all_of(first, [](unsigned char ch) { return ch >= 32 && ch <= 126; })) {
    return std::nullopt;
  }
  return QString::fromLatin1(first);
}

MediaNetbiosName::MediaNetbiosName(MediaLanEndpoint endpoint, QObject* parent)
    : QObject(parent), endpoint_(std::move(endpoint)), socket_(this), timer_(this) {
  socket_.setProxy(QNetworkProxy::NoProxy);
  timer_.setSingleShot(true);
  connect(&socket_, &QUdpSocket::readyRead, this, [this] { accept(); });
  connect(&timer_, &QTimer::timeout, this, [this] { settle({}); });
}

bool MediaNetbiosName::observeMediaClient(const QHostAddress& peer, QByteArrayView userAgent, std::uint16_t port) {
  if (userAgent.empty() || userAgent.size() > 512) { return false; }
  static const QRegularExpression agent(QStringLiteral(R"((?:DLNADOC|UPnP)/[0-9]+(?:\.[0-9]+)*)"),
      QRegularExpression::CaseInsensitiveOption);
  return agent.match(QString::fromLatin1(userAgent)).hasMatch() && request(peer, port, 2s);
}

bool MediaNetbiosName::request(const QHostAddress& peer, std::uint16_t port, std::chrono::milliseconds timeout) {
  if (QThread::currentThread() != thread() || !QAbstractEventDispatcher::instance() ||
      !endpoint_.available() || !endpoint_.accepts(peer) || port == 0 ||
      (!endpoint_.address().isLoopback() && port != nameServicePort) || timeout < 100ms || timeout > 20s) {
    return false;
  }
  const Peer target{peer.toIPv4Address(), port};
  if (const auto cached = results_.find(target); cached != results_.end() && cached->second.expires > Clock::now()) {
    return true;
  }
  if (active_ == target || std::ranges::any_of(pending_, [&](const Query& query) { return query.peer == target; })) {
    return true;
  }
  if (pending_.size() >= maximumPending) { return false; }
  pending_.push_back({target, timeout});
  startNext();
  return true;
}

void MediaNetbiosName::startNext() {
  while (!active_ && !pending_.empty()) {
    const auto query = pending_.front();
    pending_.pop_front();
    if (endpoint_.available() && socket_.state() == QAbstractSocket::UnconnectedState &&
        socket_.bind(endpoint_.address(), 0, QUdpSocket::DontShareAddress)) {
      transaction_ = static_cast<std::uint16_t>(QRandomGenerator::global()->bounded(1u, 65536u));
      const auto bytes = makeNetbiosNameQuery(transaction_);
      QNetworkDatagram packet(bytes, QHostAddress(query.peer.first), query.peer.second);
      packet.setInterfaceIndex(static_cast<uint>(endpoint_.interfaceIndex()));
      if (socket_.writeDatagram(packet) == bytes.size()) {
        active_ = query.peer;
        timer_.start(query.timeout);
        return;
      }
      socket_.close();
    }
  }
}

std::optional<QString> MediaNetbiosName::name(const QHostAddress& peer, std::uint16_t port) const {
  if (!endpoint_.accepts(peer)) { return std::nullopt; }
  const auto found = results_.find(Peer{peer.toIPv4Address(), port});
  if (found == results_.end() || found->second.expires <= Clock::now() || !endpoint_.available()) { return std::nullopt; }
  return found->second.name;
}

std::uint64_t MediaNetbiosName::revision() {
  const auto now = Clock::now();
  std::erase_if(results_, [&](const auto& result) {
    if (result.second.expires > now) { return false; }
    if (!result.second.name.isEmpty()) { ++revision_; }
    return true;
  });
  return revision_;
}

void MediaNetbiosName::clear() {
  timer_.stop();
  active_.reset();
  pending_.clear();
  socket_.close();
  results_.clear();
  ++revision_;
}

void MediaNetbiosName::accept() {
  for (unsigned turn = 0; turn < 16 && socket_.hasPendingDatagrams(); ++turn) {
    const auto packet = socket_.receiveDatagram(maximumPacket + 1);
    if (active_ && packet.interfaceIndex() == static_cast<uint>(endpoint_.interfaceIndex()) &&
        packet.senderAddress() == QHostAddress(active_->first) && packet.senderPort() == active_->second) {
      if (auto decoded = decodeNetbiosName(packet.data(), transaction_)) {
        settle(std::move(*decoded));
        return;
      }
    }
  }
}

void MediaNetbiosName::settle(QString name) {
  if (active_) {
    remember(*active_, std::move(name));
    active_.reset();
  }
  timer_.stop();
  socket_.close();
  startNext();
}

void MediaNetbiosName::remember(Peer peer, QString name) {
  const auto old = results_.find(peer);
  if (old == results_.end() && results_.size() >= maximumResults) {
    const auto first = std::ranges::min_element(results_, {}, [](const auto& result) { return result.second.expires; });
    if (!first->second.name.isEmpty()) { ++revision_; }
    results_.erase(first);
  }
  if (!name.isEmpty() || (old != results_.end() && !old->second.name.isEmpty())) { ++revision_; }
  const auto lifetime = name.isEmpty() ? negativeLifetime : positiveLifetime;
  results_.insert_or_assign(peer, Entry{std::move(name), Clock::now() + lifetime});
}

} // namespace biglybtc::media
