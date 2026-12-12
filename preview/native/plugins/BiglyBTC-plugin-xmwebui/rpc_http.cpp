// SPDX-License-Identifier: GPL-2.0-or-later
#include "rpc_http.hpp"

#include <QAbstractEventDispatcher>
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QFile>
#include <QJsonDocument>
#include <QNetworkProxy>
#include <QPointer>
#include <QResource>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <boost/asio/buffer.hpp>
#include <boost/beast/http.hpp>
#include <algorithm>
#include <sstream>

static void initialiseXmwebuiAssets() {
  [[maybe_unused]] static const bool initialised = [] {
    Q_INIT_RESOURCE(xmwebui_assets);
    return true;
  }();
}

namespace biglybtc::plugins::rpc {
namespace {
namespace http = boost::beast::http;
using namespace std::chrono_literals;
constexpr std::size_t maxHeader = 8192;
constexpr std::size_t maxBody = 256 * 1024;
constexpr qsizetype maxReply = 1024 * 1024;
// The bundled page loads styles and scripts in parallel while the browser
// negotiates Basic authentication and opens speculative loopback connections.
constexpr auto activeConnections = 16;
constexpr auto sessionHeader = "X-Transmission-Session-Id";
using Request = http::request<http::string_body>;

bool matchesDigest(QByteArrayView left, QByteArrayView right) {
  if (left.size() != right.size() || left.empty()) { return false; }
  unsigned char mismatch = 0;
  for (qsizetype i = 0; i < left.size(); ++i) { mismatch |= static_cast<unsigned char>(left[i] ^ right[i]); }
  return mismatch == 0;
}

bool basicUser(QByteArrayView user) {
  return !user.empty() && user.size() <= 128 && !user.contains(':') &&
      std::ranges::all_of(user, [](unsigned char c) { return c >= 33 && c <= 126; });
}

bool authorized(const Request& request, const HttpCredentials& credentials) {
  if (request.count(http::field::authorization) != 1) { return false; }
  const auto field = request[http::field::authorization];
  if (field.size() <= 6 || field.size() > 512 || !boost::beast::iequals(field.substr(0, 6), "Basic ")) {
    return false;
  }
  const auto bytes = QByteArray(field.data() + 6, static_cast<qsizetype>(field.size() - 6));
  const auto decoded = QByteArray::fromBase64Encoding(bytes, QByteArray::AbortOnBase64DecodingErrors);
  return decoded && credentials.matches(decoded.decoded);
}

bool exactLocalAuthority(const Request& request, quint16 port) {
  if (request.count(http::field::host) != 1) { return false; }
  const auto value = request[http::field::host];
  const auto asText = QByteArray(value.data(), static_cast<qsizetype>(value.size())).toLower();
  const auto suffix = ':' + QByteArray::number(port);
  return asText == "127.0.0.1" || asText == "localhost" || asText == "127.0.0.1" + suffix || asText == "localhost" + suffix;
}

bool localRpcRequestOrigin(const Request& request, quint16 port) {
  if (request.count(http::field::origin) > 1 || request.count("Sec-Fetch-Site") > 1) { return false; }
  if (request.count("Sec-Fetch-Site")) {
    const auto site = request["Sec-Fetch-Site"];
    if (site != "same-origin" && site != "none") { return false; }
  }
  if (!request.count(http::field::origin)) { return true; }
  const auto host = request[http::field::host];
  const auto hostname = host.substr(0, host.find(':'));
  auto origin = std::string("http://") + std::string(hostname.data(), hostname.size());
  if (port != 80) { origin += ':' + std::to_string(port); }
  return boost::beast::iequals(request[http::field::origin], origin);
}

Headers sessionHeaders(const Request& request) {
  Headers headers;
  if (request.count(sessionHeader)) {
    const auto bytes = request[sessionHeader];
    headers.insert(QStringLiteral("x-transmission-session-id"), bytes.empty() ? QStringLiteral("") : QString::fromLatin1(bytes));
  }
  if (request.count(http::field::cookie)) { headers.insert(QStringLiteral("cookie"), QString::fromLatin1(request[http::field::cookie])); }
  return headers;
}

struct Reply {
  http::status code;
  QByteArray data{};
  const char* contentType = "text/plain; charset=UTF-8";
  bool session = false;
  const char* allow = nullptr;
  const char* location = nullptr;
  std::optional<quint64> headLength{};
  bool webAsset = false;
  bool attachment = false;
  ReplyCommit commit{};
};

Reply routeWeb(const Request& request, std::string_view path) {
  using Result = http::status;
  constexpr std::string_view root = "/transmission/web/";
  const bool redirect = path == "/" || path == "/transmission" || path == "/transmission/" ||
      path == "/transmission/web";
  if (!redirect && !path.starts_with(root)) { return {Result::not_found}; }
  const bool head = request.method() == http::verb::head;
  if (!head && request.method() != http::verb::get) {
    return {.code = Result::method_not_allowed, .allow = "GET, HEAD"};
  }
  if (!request.body().empty() || request.chunked() || request.count(http::field::expect) != 0) {
    return {Result::bad_request};
  }
  if (redirect) { return {.code = Result::found, .location = "/transmission/web/"}; }
  auto name = path.substr(root.size());
  if (name.empty()) { name = "index.html"; }
  if (name.size() > 256 || !std::ranges::all_of(name, [](char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
          c == '/' || c == '-' || c == '_' || c == '.';
    })) { return {Result::not_found}; }
  const auto asset = QString::fromLatin1(name.data(), static_cast<qsizetype>(name.size()));
  const auto segments = asset.split(u'/');
  if (std::ranges::any_of(segments, [](const auto& segment) {
      return segment.isEmpty() || segment == u"." || segment == u"..";
    })) { return {Result::not_found}; }
  const char* type = nullptr;
  const bool attachment = name == "javascript/easyxdm-2.4.18.4.swf";
  if (name.ends_with(".html")) { type = "text/html; charset=UTF-8"; }
  else if (name.ends_with(".css")) { type = "text/css; charset=UTF-8"; }
  else if (name.ends_with(".js")) { type = "text/javascript; charset=UTF-8"; }
  else if (name.ends_with(".png")) { type = "image/png"; }
  else if (name.ends_with(".ico")) { type = "image/x-icon"; }
  else if (name.ends_with(".gif")) { type = "image/gif"; }
  else if (name == "WEB_SOURCE_PROVENANCE.json") { type = "application/json; charset=UTF-8"; }
  else if (name == "LICENSE" || name == "BiglyBT.README") { type = "text/plain; charset=UTF-8"; }
  else if (attachment) { type = "application/octet-stream"; }
  if (!type) { return {Result::not_found}; }
  QFile resource(QStringLiteral(":/biglybtc/xmwebui/") + asset);
  if (!resource.open(QIODevice::ReadOnly)) { return {Result::not_found}; }
  const auto size = resource.size();
  if (size < 0 || size >= maxReply) { return {Result::internal_server_error}; }
  if (head) {
    return {.code = Result::ok, .contentType = type, .headLength = static_cast<quint64>(size), .webAsset = true,
        .attachment = attachment};
  }
  auto data = resource.read(size);
  if (data.size() != size) { return {Result::internal_server_error}; }
  return {.code = Result::ok, .data = std::move(data), .contentType = type, .webAsset = true, .attachment = attachment};
}

Reply routeRpc(const Request& request, quint16 port, QByteArrayView session, const HttpCredentials& credentials,
    const Dispatcher& dispatcher, const PairingHandler& pairingHandler) {
  using Result = http::status;
  if (!exactLocalAuthority(request, port) || request.count(sessionHeader) > 1 || request.count(http::field::cookie) > 1 ||
      request.count(http::field::content_length) > 1) {
    return {Result::bad_request};
  }
  if (!authorized(request, credentials)) { return {Result::unauthorized}; }
  const auto target = request.target();
  const bool pairing = pairingHandler && std::string_view(target.data(), target.size()).starts_with("/pairing/tunnel/");
  // The original remote.js uses ./transmission/rpc relative to the web page.
  if (!pairing && target != "/transmission/rpc" && target != "/transmission/web/transmission/rpc" && target != "/rpc") {
    const auto path = std::string_view(target.data(), target.size());
    return routeWeb(request, path.substr(0, path.find('?')));
  }
  if (!pairing && request.method() != http::verb::post) { return {Result::method_not_allowed}; }
  if (!localRpcRequestOrigin(request, port)) { return {Result::forbidden}; }
  if (request.chunked() || request.count(http::field::content_encoding) != 0 || request.count(http::field::expect) != 0) {
    return {Result::unsupported_media_type};
  }
  const auto path = QString::fromLatin1(target);
  const auto headers = sessionHeaders(request);
  const auto expected = QString::fromLatin1(session);
  const auto valid = sessionValid(pairing ? QStringLiteral("/transmission/rpc") : path, headers, !pairing, expected);
  if (!valid) { return {Result::bad_request}; }
  if (!*valid) {
    return {.code = Result::conflict, .data = "You_didn_t_set_the_X-Transmission-Session-Id", .session = true};
  }
  if (pairing) {
    const auto method = request.method_string();
    try {
      auto response = pairingHandler(QByteArrayView(method.data(), method.size()),
          QByteArrayView(target.data(), target.size()), QByteArrayView(request.body()));
      if (response.body.size() >= maxReply) { return {Result::internal_server_error}; }
      return {.code = static_cast<Result>(response.status), .data = std::move(response.body),
          .contentType = response.encrypted ? "application/octet-stream" : "application/json; charset=UTF-8",
          .session = true, .commit = std::move(response.commit)};
    } catch (...) { return {Result::internal_server_error}; }
  }
  if (request.body().empty()) {
    const auto validHeader = sessionValid(path, headers, false, expected);
    if (!validHeader || !*validHeader) { return {.code = Result::conflict, .session = true}; }
  }
  const auto decoded = QJsonDocument::fromJson(QByteArrayView(request.body()).toByteArray());
  try {
    ReplyCommit commit;
    const auto result = process(decoded.isObject() ? std::optional{decoded.object()} : std::nullopt, dispatcher, maxReply - 1, &commit);
    if (!result) {
      const auto status = result.error() == OuterError::Permission ? Result::forbidden :
          result.error() == OuterError::MissingDispatcher ? Result::service_unavailable : Result::bad_request;
      return {.code = status, .session = true};
    }
    auto json = QJsonDocument(*result).toJson(QJsonDocument::Compact);
    if (json.size() >= maxReply) { return {Result::internal_server_error}; }
    json += '\n';
    return {.code = Result::ok, .data = std::move(json), .contentType = "application/json; charset=UTF-8", .session = true,
        .commit = std::move(commit)};
  } catch (...) {
    return {Result::internal_server_error};
  }
}

Reply routeLocalGet(const Request& request, quint16 port, const LocalGetHandler& handler) {
  using Result = http::status;
  if (!exactLocalAuthority(request, port) || request.chunked() || !request.body().empty() ||
      request.count(http::field::content_length) > 1 || request.count(http::field::expect)) {
    return {Result::bad_request};
  }
  if (!localRpcRequestOrigin(request, port)) { return {Result::forbidden}; }
  if (request.method() != http::verb::get) { return {.code = Result::method_not_allowed, .allow = "GET"}; }
  try {
    const auto target = request.target();
    auto reply = handler(QByteArrayView(target.data(), static_cast<qsizetype>(target.size())));
    if (reply.body.size() >= maxReply) { return {Result::internal_server_error}; }
    return {.code = static_cast<Result>(reply.status), .data = std::move(reply.body),
        .contentType = reply.json ? "application/json; charset=UTF-8" : "text/plain; charset=UTF-8",
        .commit = std::move(reply.commit)};
  } catch (...) { return {Result::internal_server_error}; }
}
} // namespace

std::optional<HttpCredentials> HttpCredentials::fromBasic(QByteArrayView user, QByteArrayView password) {
  if (!basicUser(user) || password.empty() || password.size() > 256) {
    return std::nullopt;
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  hash.addData(user);
  hash.addData(QByteArrayView(":"));
  hash.addData(password);
  HttpCredentials result;
  result.digest_ = hash.result();
  return result;
}

std::optional<HttpCredentials> HttpCredentials::fromOriginal(QByteArrayView user, QByteArrayView sha1) {
  if (!basicUser(user) || sha1.size() != 20) { return std::nullopt; }
  HttpCredentials result;
  result.digest_ = sha1.toByteArray();
  result.originalUser_ = user.toByteArray();
  return result;
}

bool HttpCredentials::valid() const {
  return originalUser_.isEmpty() ? digest_.size() == 32 : digest_.size() == 20;
}

bool HttpCredentials::matches(QByteArrayView decoded) const {
  if (!valid()) { return false; }
  if (originalUser_.isEmpty()) {
    return matchesDigest(QCryptographicHash::hash(decoded, QCryptographicHash::Sha256), digest_);
  }
  const auto separator = decoded.indexOf(':');
  if (separator <= 0 || separator + 1 >= decoded.size()) { return false; }
  const auto password = QCryptographicHash::hash(decoded.sliced(separator + 1), QCryptographicHash::Sha1);
  const bool userMatches = matchesDigest(decoded.first(separator), originalUser_);
  const bool passwordMatches = matchesDigest(password, digest_);
  return userMatches && passwordMatches;
}

class LocalRpcHttpServer::Connection final : public QObject {
public:
  Connection(LocalRpcHttpServer& server, QTcpSocket* socket)
      : QObject(&server), server_(server), socket_(socket), deadline_(this) {
    socket_->setParent(this);
    socket_->setReadBufferSize(16384);
    parser_.header_limit(maxHeader);
    parser_.body_limit(maxBody);
    parser_.eager(true);
    deadline_.setSingleShot(true);
    connect(&deadline_, &QTimer::timeout, this, [this] { replyCommit_ = {}; socket_->abort(); deleteLater(); });
    connect(socket_, &QTcpSocket::disconnected, this, &QObject::deleteLater);
    connect(socket_, &QTcpSocket::errorOccurred, this, [this] { replyCommit_ = {}; });
    connect(socket_, &QTcpSocket::bytesWritten, this, [this] { finishWrittenReply(); }, Qt::QueuedConnection);
    connect(socket_, &QTcpSocket::readyRead, this, [this] { receive(); });
    deadline_.start(3s);
  }

  void receive() {
    if (responded_) { return; }
    if (dispatchPending_) { answer({http::status::bad_request}); return; }
    buffer_ += socket_->readAll();
    if (received_ + static_cast<std::size_t>(buffer_.size()) > maxHeader + maxBody) {
      answer({http::status::payload_too_large});
      return;
    }
    boost::beast::error_code error;
    const auto read = parser_.put(boost::asio::buffer(buffer_.constData(), static_cast<std::size_t>(buffer_.size())), error);
    received_ += read;
    buffer_.remove(0, static_cast<qsizetype>(read));
    if (error && error != http::error::need_more) {
      answer({error == http::error::body_limit ? http::status::payload_too_large : http::status::bad_request});
      return;
    }
    if (parser_.is_done()) {
      if (!buffer_.isEmpty()) { answer({http::status::bad_request}); return; }
      dispatchPending_ = true;
      QMetaObject::invokeMethod(this, [this] {
        if (responded_) { return; }
        QPointer<Connection> guard(this);
        const auto get = server_.get_;
        const auto dispatch = server_.dispatch_;
        auto reply = get ? routeLocalGet(parser_.get(), server_.port(), get) :
            routeRpc(parser_.get(), server_.port(), server_.session_, server_.credentials_, dispatch, server_.pairing_);
        if (guard && !responded_) { answer(std::move(reply)); }
      }, Qt::QueuedConnection);
    }
  }

private:
  void finishWrittenReply() {
    if (!writeAccepted_ || socket_->state() != QAbstractSocket::ConnectedState || socket_->bytesToWrite() != 0) { return; }
    writeAccepted_ = false;
    if (expiry_.hasExpired()) { replyCommit_ = {}; socket_->abort(); return; }
    deadline_.stop();
    QPointer<Connection> guard(this);
    if (auto commit = std::move(replyCommit_)) { commit(); }
    if (guard) { socket_->disconnectFromHost(); }
  }

  void answer(Reply outcome) {
    responded_ = true;
    http::response<http::string_body> response(outcome.code, 11);
    response.keep_alive(false);
    response.set(http::field::cache_control, "no-store");
    if (outcome.session) {
      response.set(sessionHeader, server_.session_.toStdString());
      response.set(http::field::set_cookie, std::string(sessionHeader) + '=' + server_.session_.toStdString() +
          "; path=/; HttpOnly; SameSite=Strict");
    }
    if (outcome.code == http::status::unauthorized) { response.set(http::field::www_authenticate, "Basic realm=\"BiglyBTC\""); }
    if (outcome.code == http::status::method_not_allowed) {
      response.set(http::field::allow, outcome.allow ? outcome.allow : "POST");
    }
    if (outcome.location) { response.set(http::field::location, outcome.location); }
    if (outcome.attachment) { response.set(http::field::content_disposition, "attachment"); }
    if (outcome.webAsset) {
      response.set("X-Content-Type-Options", "nosniff");
      // The hashes allow the stock search submit handler and the row button's no-op URL.
      response.set("Content-Security-Policy", "default-src 'self'; script-src 'self' 'unsafe-hashes' "
          "'sha256-8tk8qrWKT/YeSfo4RTZXBffm1oR0QJilOKr4FGQVQ9s=' "
          "'sha256-97l24HYIWEdSIQ8PoMHzpxiGCZuyBDXtN19RPKFsOgk='; "
          "img-src 'self' data:; style-src 'self' 'unsafe-inline'; object-src 'none'; frame-ancestors 'none'; base-uri 'none'");
    }
    response.set(http::field::content_type, outcome.contentType);
    response.body() = outcome.data.toStdString();
    response.prepare_payload();
    if (outcome.headLength) { response.content_length(*outcome.headLength); }
    std::ostringstream wire;
    wire << response;
    const auto data = std::move(wire).str();
    if (socket_->write(data.data(), static_cast<qint64>(data.size())) != static_cast<qint64>(data.size())) {
      socket_->abort();
    } else {
      replyCommit_ = std::move(outcome.commit);
      writeAccepted_ = true;
      finishWrittenReply();
    }
  }

  LocalRpcHttpServer& server_;
  QTcpSocket* socket_;
  QTimer deadline_;
  QDeadlineTimer expiry_{3000, Qt::PreciseTimer};
  ReplyCommit replyCommit_;
  bool writeAccepted_ = false;
  bool dispatchPending_ = false;
  http::request_parser<http::string_body> parser_;
  QByteArray buffer_;
  std::size_t received_ = 0;
  bool responded_ = false;
};

LocalRpcHttpServer::LocalRpcHttpServer(QObject* parent) : QObject(parent), listener_(this) {
  listener_.setProxy(QNetworkProxy::NoProxy);
  listener_.setMaxPendingConnections(activeConnections);
  connect(&listener_, &QTcpServer::newConnection, this, [this] { accept(); });
}

LocalRpcHttpServer::~LocalRpcHttpServer() { stop(); }

bool LocalRpcHttpServer::start(quint16 port, HttpCredentials credentials, Dispatcher dispatch, PairingHandler pairing) {
  if (QThread::currentThread() != thread() || !QAbstractEventDispatcher::instance() || listener_.isListening() ||
      !credentials.valid() || !dispatch || !listener_.listen(QHostAddress::LocalHost, port)) {
    return false;
  }
  initialiseXmwebuiAssets();
  credentials_ = std::move(credentials);
  dispatch_ = std::move(dispatch);
  pairing_ = std::move(pairing);
  session_ = QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1();
  return true;
}

bool LocalRpcHttpServer::startLocalGet(quint16 port, LocalGetHandler handler) {
  if (QThread::currentThread() != thread() || !QAbstractEventDispatcher::instance() || listener_.isListening() ||
      !handler || !listener_.listen(QHostAddress::LocalHost, port)) {
    return false;
  }
  get_ = std::move(handler);
  return true;
}

void LocalRpcHttpServer::stop() {
  listener_.close();
  while (!open_.empty()) { delete *open_.begin(); }
  while (listener_.hasPendingConnections()) { delete listener_.nextPendingConnection(); }
  credentials_ = {};
  dispatch_ = {};
  pairing_ = {};
  get_ = {};
  session_.clear();
}

void LocalRpcHttpServer::accept() {
  while (auto* socket = listener_.nextPendingConnection()) {
    if (open_.size() >= activeConnections || socket->peerAddress() != QHostAddress::LocalHost) {
      socket->abort();
      socket->deleteLater();
      continue;
    }
    auto* owner = new Connection(*this, socket);
    open_.insert(owner);
    connect(owner, &QObject::destroyed, this, [this, owner] { open_.erase(owner); });
    if (socket->bytesAvailable() > 0) { owner->receive(); }
  }
}

} // namespace biglybtc::plugins::rpc
