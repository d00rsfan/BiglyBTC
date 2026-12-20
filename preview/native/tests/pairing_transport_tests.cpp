// SPDX-License-Identifier: GPL-2.0-or-later
#include "registration_transport.hpp"
#include "plugin_release_test_tls.hpp"

#include <QCoreApplication>
#include <QUrlQuery>
#include <array>
#include <iostream>

namespace {
using namespace biglybtc::pairing;
using namespace std::chrono_literals;
using biglybtc::update::test::OwnedConnectProxy;
using biglybtc::update::test::require;
using Error = RegistrationError;

void exercise() {
  const auto fixture = biglybtc::update::test::generatedCertificate("pair.biglybt.com", "DNS:pair.biglybt.com");
  auto server = QSslConfiguration::defaultConfiguration();
  server.setLocalCertificate(fixture.certificate);
  server.setPrivateKey(fixture.key);
  server.setPeerVerifyMode(QSslSocket::VerifyNone);
  server.setProtocol(QSsl::TlsV1_2OrLater);
  OwnedConnectProxy proxy(server, "d8:min_secsi12e3:repd2:ac7:OWNED01ee");
  proxy.additionalConnectTarget = "pair.biglybt.com:443";
  const auto key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>(
      EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime192v2"), EVP_PKEY_free);
  require(bool(key), "Generate pairing identity");
  std::array<unsigned char, 20> id{};
  id.fill(33);
  RegistrationOptions options{QNetworkProxy(), QStringLiteral("0.1+test"), QStringLiteral("en_US")};
  options.tls.setCaCertificates({fixture.certificate});
  options.timeout = 5s;
  const RegistrationRequest allocate{Operation::Allocate, {}};
  const auto send = [&](const RegistrationRequest& input) {
    return sendRegistration(input, id, key.get(), options);
  };
  require(send(allocate) == std::unexpected(Error::Route), "Reject implicit network routes");
  options.route = QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), proxy.serverPort());
  require(send({Operation::Update, {}, 9091}) == std::unexpected(Error::InvalidRequest), "Reject missing code");
  require(proxy.destinations.isEmpty(), "Invalid inputs must not start a connection");
  const auto allocated = send(allocate);
  require(allocated && allocated->accessCode == "OWNED01" && allocated->minimum == 12s, "Read access code");
  require(send({Operation::Update, allocated->accessCode, 9091}).has_value(), "Register xmwebui");
  require(send({Operation::Disable, allocated->accessCode}).has_value(), "Withdraw xmwebui");
  require(proxy.requests.size() == 3 && proxy.destinations.size() == 3, "One TLS request per operation");
  for (int i = 0; i < 3; ++i) {
    const auto fields = proxy.requests[i].split(' ');
    require(proxy.destinations[i] == proxy.additionalConnectTarget && fields.size() == 3 &&
        fields[0] == "GET" && fields[2] == "HTTP/1.1", "Pairing service only");
    const auto url = QUrl::fromEncoded(fields[1]);
    const QUrlQuery query(url);
    require(url.path() == (i ? "/pairing/client/update" : "/pairing/client/allocate") &&
        query.queryItems().size() == 5 && query.queryItemValue("app") == "BiglyBTC" &&
        query.queryItemValue("ver", QUrl::FullyDecoded) == "0.1+test" &&
        query.queryItemValue("locale") == "en_US" && !query.queryItemValue("request").isEmpty() &&
        !query.queryItemValue("sig").isEmpty(), "Original signed query fields");
  }
  proxy.mode = OwnedConnectProxy::Mode::OtherRepository;
  require(send(allocate) == std::unexpected(Error::Transport) && proxy.destinations.size() == 4,
      "Never follow a redirect with pairing data");
  proxy.mode = OwnedConnectProxy::Mode::Good;
  const auto trusted = options.tls;
  options.tls = QSslConfiguration::defaultConfiguration();
  options.tls.setPeerVerifyMode(QSslSocket::VerifyNone);
  require(send(allocate) == std::unexpected(Error::Transport) && proxy.requests.size() == 4,
      "Never submit the signed query to an untrusted peer");
  options.tls = trusted;
  proxy.mode = OwnedConnectProxy::Mode::EarlyClose;
  const auto before = proxy.requests.size();
  require(send(allocate) == std::unexpected(Error::Transport) && proxy.requests.size() == before + 1,
      "Never repeat an allocation if the service closes without a response");
  const QByteArray body = "d3:repd2:ac7:OWNED01ee";
  proxy.heldResponse = "HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
  require(send(allocate).has_value(), "Accept a framed reply without waiting for socket close");
  proxy.heldResponse = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" +
      QByteArray::number(body.size(), 16) + "\r\n" + body + "\r\n0\r\n\r\n";
  require(send(allocate).has_value(), "Accept completed chunks without waiting for socket close");
  proxy.heldResponse = "HTTP/1.1 500 Error\r\nContent-Length: 0\r\n\r\n";
  require(send(allocate) == std::unexpected(Error::Transport), "Reject errors on a held connection");
  proxy.heldResponse.clear();
  proxy.mode = OwnedConnectProxy::Mode::Silent;
  options.timeout = 200ms;
  require(send(allocate) == std::unexpected(Error::Deadline), "Bound a stalled connection");
  options.timeout = 5s;
  std::stop_source stop;
  options.cancellation = stop.get_token();
  proxy.connectObserved = [&] { stop.request_stop(); };
  require(send(allocate) == std::unexpected(Error::Cancelled), "Cancel a stalled request");
  const auto count = proxy.destinations.size();
  require(send(allocate) == std::unexpected(Error::Cancelled) && proxy.destinations.size() == count,
      "No network after cancellation");
  options.cancellation = {};
  const auto padded = "d3:repd2:ac7:OWNED012:qr131072:" + QByteArray(131072, 'x') + "ee";
  OwnedConnectProxy withQr(server, padded);
  withQr.additionalConnectTarget = proxy.additionalConnectTarget;
  options.route.setPort(withQr.serverPort());
  require(send(allocate).has_value(), "Accept a valid reply spanning several TLS reads");
  OwnedConnectProxy oversized(server, QByteArray(1024 * 1024 + 1, 'x'));
  oversized.additionalConnectTarget = proxy.additionalConnectTarget;
  options.route.setPort(oversized.serverPort());
  require(send(allocate) == std::unexpected(Error::Response), "Reject an oversized reply");
}
} // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  try {
    exercise();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
