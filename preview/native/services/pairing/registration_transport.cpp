// SPDX-License-Identifier: GPL-2.0-or-later
#include "registration_transport.hpp"

#include <QEventLoop>
#include "http_response.hpp"
#include <QSslSocket>
#include <QTimer>
#include <QUrl>

namespace biglybtc::pairing {
namespace {
using Error = RegistrationError;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr qint64 WireLimit = 1024 * 1024 + 64 * 1024;

bool allowedRoute(const QNetworkProxy& route) {
  if (route.type() == QNetworkProxy::NoProxy) { return true; }
  return (route.type() == QNetworkProxy::HttpProxy || route.type() == QNetworkProxy::Socks5Proxy) &&
      !route.hostName().isEmpty() && route.port() &&
      route.capabilities().testFlag(QNetworkProxy::TunnelingCapability) &&
      route.capabilities().testFlag(QNetworkProxy::HostNameLookupCapability);
}
} // namespace

std::expected<RegistrationReply, RegistrationError> sendRegistration(const RegistrationRequest& input,
    std::span<const unsigned char, 20> secureId, EVP_PKEY* identity, const RegistrationOptions& options) {
  if (options.cancellation.stop_requested()) { return std::unexpected(Error::Cancelled); }
  if (!allowedRoute(options.route)) { return std::unexpected(Error::Route); }
  if (options.version.isEmpty() || options.version.size() > 64 || options.locale.size() > 64 ||
      options.timeout <= 0ms || options.timeout > 30s) { return std::unexpected(Error::InvalidRequest); }
  const auto deadline = Clock::now() + options.timeout;
  const auto payload = signRegistration(input, secureId, identity);
  if (!payload) { return std::unexpected(Error::InvalidRequest); }
  QByteArray url = "/pairing/client/";
  url += input.operation == Operation::Allocate ? "allocate" : "update";
  url += "?request=" + payload->request + "&ver=" + QUrl::toPercentEncoding(options.version) +
      "&app=BiglyBTC&locale=" + QUrl::toPercentEncoding(options.locale) + "&sig=" + payload->signature;
  const QByteArray packet = "GET " + url + " HTTP/1.1\r\nHost: pair.biglybt.com\r\n"
      "Connection: close\r\nAccept-Encoding: identity\r\n\r\n";
  const QString host = QStringLiteral("pair.biglybt.com");
  auto tls = options.tls;
  tls.setProtocol(QSsl::TlsV1_2OrLater);
  tls.setPeerVerifyMode(QSslSocket::VerifyPeer);
  tls.setAllowedNextProtocols({QSslConfiguration::NextProtocolHttp1_1});

  // Allocation is state-changing despite the original GET method. A higher
  // level HTTP client can transparently resubmit the request on an empty EOF.
  QSslSocket socket;
  socket.setProxy(options.route);
  socket.setSslConfiguration(tls);
  socket.setPeerVerifyName(host);
  socket.setReadBufferSize(WireLimit + 1);
  QByteArray wire;
  bool sent = false, failed = false, closed = false;
  QTimer timeout, cancellation;
  QEventLoop loop;
  timeout.setSingleShot(true);
  timeout.setTimerType(Qt::PreciseTimer);
  services::http::Response response;
  qsizetype headerEnd = -1;
  std::optional<qsizetype> expected;
  bool chunked = false;
  const auto read = [&] {
    if (!sent || response.complete || response.unsupported || wire.size() > WireLimit) { return; }
    const auto previous = wire.size();
    if (socket.bytesAvailable() > 0) { wire += socket.read(WireLimit + 1 - wire.size()); }
    if (wire.size() > WireLimit) { loop.quit(); return; }
    if (wire.isEmpty()) { return; }
    // The shared decoder owns framing validation. Use lengths only to
    // avoid repeatedly decoding an incomplete body on short reads.
    if (!closed && headerEnd < 0) {
      headerEnd = wire.indexOf("\r\n\r\n", previous > 3 ? previous - 3 : 0);
      if (headerEnd < 0 && wire.size() <= 16384 + 3) { return; }
      if (headerEnd >= 0 && headerEnd <= 16384) {
        for (const auto& line : wire.left(headerEnd).toLower().split('\n')) {
          if (line.startsWith("content-length:")) {
            const auto length = line.mid(15).trimmed().toULongLong();
            if (length <= WireLimit) { expected = headerEnd + 4 + static_cast<qsizetype>(length); }
          }
          if (line.startsWith("transfer-encoding:")) { chunked = true; }
        }
      }
    } else if (!closed && !(expected && wire.size() >= *expected) &&
        !(chunked && wire.endsWith("0\r\n\r\n"))) { return; }
    response = services::http::decodeResponse(wire, closed, services::http::ResponseProfile::Pairing);
    if (response.complete || response.unsupported) { loop.quit(); }
  };
  QObject::connect(&socket, &QSslSocket::encrypted, &loop, [&] {
    if (sent || failed || options.cancellation.stop_requested() || Clock::now() >= deadline ||
        socket.write(packet) != packet.size()) {
      failed = true;
      loop.quit();
      return;
    }
    sent = true;
  });
  QObject::connect(&socket, &QSslSocket::readyRead, &loop, read);
  QObject::connect(&socket, &QSslSocket::sslErrors, &loop, [&] {
    failed = true;
    loop.quit();
  });
  QObject::connect(&socket, &QSslSocket::errorOccurred, &loop, [&](QAbstractSocket::SocketError error) {
    if (error != QAbstractSocket::RemoteHostClosedError) {
      failed = true;
      loop.quit();
    }
  });
  QObject::connect(&socket, &QSslSocket::disconnected, &loop, [&] {
    closed = true;
    read();
    loop.quit();
  });
  QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
  QObject::connect(&cancellation, &QTimer::timeout, &loop, [&] {
    if (options.cancellation.stop_requested()) { loop.quit(); }
  });
  if (options.cancellation.stop_possible()) { cancellation.start(25); }
  if (options.cancellation.stop_requested()) { return std::unexpected(Error::Cancelled); }
  const auto remaining = deadline - Clock::now();
  if (remaining <= 0ns) { return std::unexpected(Error::Deadline); }
  timeout.start(std::chrono::ceil<std::chrono::milliseconds>(remaining));
  if (!timeout.isActive() || Clock::now() >= deadline) { return std::unexpected(Error::Deadline); }
  socket.connectToHostEncrypted(host, 443);
  if (!failed && !closed && !response.complete && !response.unsupported && wire.size() <= WireLimit) { loop.exec(); }
  QObject::disconnect(&socket, nullptr, &loop, nullptr);
  socket.abort();
  if (options.cancellation.stop_requested()) { return std::unexpected(Error::Cancelled); }
  if (!timeout.isActive() || Clock::now() >= deadline) { return std::unexpected(Error::Deadline); }
  if (wire.size() > WireLimit) { return std::unexpected(Error::Response); }
  if (failed || !sent || wire.isEmpty()) { return std::unexpected(Error::Transport); }

  if (response.failed || response.redirectStatus || response.basicAuthentication) {
    return std::unexpected(Error::Transport);
  }
  if (!response.complete || response.unsupported) { return std::unexpected(Error::Response); }
  auto result = parseRegistrationReply(input.operation, response.bytes);
  if (options.cancellation.stop_requested()) { return std::unexpected(Error::Cancelled); }
  if (Clock::now() >= deadline) { return std::unexpected(Error::Deadline); }
  if (!result) { return std::unexpected(Error::Response); }
  return std::move(*result);
}
} // namespace biglybtc::pairing
