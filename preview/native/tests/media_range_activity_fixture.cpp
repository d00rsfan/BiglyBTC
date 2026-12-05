// SPDX-License-Identifier: GPL-2.0-or-later
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QNetworkProxy>
#include <QTcpSocket>
#include <QThread>
#include <QUrl>

#include <iostream>

namespace {
constexpr QByteArrayView initialFixtureOutput = "fragment";
constexpr QByteArrayView finalFixtureOutput = "complete";

bool fetchFixtureByte(const QUrl& url, qsizetype offset) {
  QTcpSocket socket;
  socket.setProxy(QNetworkProxy::NoProxy);
  socket.connectToHost(QHostAddress::LocalHost, static_cast<quint16>(url.port()));
  if (!socket.waitForConnected(1500)) { return false; }
  const auto credential = url.userInfo().toLatin1().toBase64();
  const auto byte = QByteArray::number(offset);
  const auto request = "GET " + url.path(QUrl::FullyEncoded).toLatin1() + " HTTP/1.1\r\nHost: 127.0.0.1:" +
      QByteArray::number(url.port()) + "\r\nAuthorization: Basic " + credential +
      "\r\nRange: bytes=" + byte + '-' + byte + "\r\n\r\n";
  if (socket.write(request) != request.size()) { return false; }
  QByteArray response;
  QElapsedTimer timer;
  timer.start();
  while (socket.state() != QAbstractSocket::UnconnectedState && timer.elapsed() < 1500) {
    socket.waitForReadyRead(100);
    response += socket.readAll();
  }
  response += socket.readAll();
  return socket.state() == QAbstractSocket::UnconnectedState && response.startsWith("HTTP/1.1 206 ") &&
      response.endsWith("\r\n\r\nv");
}

int transcodeActivityFixture(const QString& output) {
  std::string line;
  if (!std::getline(std::cin, line) || line != "ffconcat version 1.0" || !std::getline(std::cin, line) ||
      !std::string_view(line).starts_with("file '") || !std::string_view(line).ends_with("'")) { return 2; }
  const auto url = QUrl::fromEncoded(QByteArray::fromStdString(line.substr(6, line.size() - 7)));
  if (url.host() != QStringLiteral("127.0.0.1") || url.port() <= 0 || url.userInfo().isEmpty()) { return 2; }
  while (std::getline(std::cin, line)) {}
  QFile fragment(output);
  if (!fragment.open(QIODevice::WriteOnly) ||
      fragment.write(initialFixtureOutput.data(), initialFixtureOutput.size()) != initialFixtureOutput.size()) { return 4; }
  fragment.close();
  std::cout << "frame=1\ntotal_size=" << initialFixtureOutput.size() << "\nprogress=continue\n" << std::flush;
  // Keep the encoder idle for longer than its watchdog while consuming verified ranges.
  for (qsizetype offset = 0; offset < 8; ++offset) {
    QThread::msleep(430);
    if (!fetchFixtureByte(url, offset)) { return 3; }
  }
  QFile result(output);
  if (!result.open(QIODevice::Append) ||
      result.write(finalFixtureOutput.data(), finalFixtureOutput.size()) != finalFixtureOutput.size()) { return 4; }
  result.close();
  std::cout << "frame=1\ntotal_size=" << initialFixtureOutput.size() + finalFixtureOutput.size() << "\nprogress=end\n";
  return 0;
}

} // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  if (argc < 3 || QByteArrayView(argv[1]) != "-nostdin") { return 2; }
  return transcodeActivityFixture(QString::fromLocal8Bit(argv[argc - 1]));
}
