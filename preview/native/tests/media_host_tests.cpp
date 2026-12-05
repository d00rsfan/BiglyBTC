// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_device_description.hpp"
#include "library_window.hpp"
#include "local_media_controls.hpp"
#include "local_media_identity.hpp"
#include "generic_renderer_profiles.hpp"
#include "media_netbios_fixture.hpp"
#include "media_renderer_session.hpp"
#include "owned_engine_fixture.hpp"
#include "profile.hpp"
#include "session_bridge.hpp"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLoggingCategory>
#include <QMenu>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QPointer>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSlider>
#include <QTableView>
#include <QNetworkProxy>
#include <QNetworkInterface>
#include <QNetworkDatagram>
#include <QTcpServer>
#include <QUdpSocket>
#include <QUrl>
#include <QSignalSpy>
#include <QTcpSocket>
#include <QtTest>
#include <atomic>
#ifdef __linux__
#include <cstring>
#include <sys/inotify.h>
#include <unistd.h>
#endif

namespace {
using namespace biglybtc;

constexpr QByteArrayView rangeLogCategory = "biglybtc.media.range";
std::atomic<qint64> waitingRange{-1};
std::atomic<QtMessageHandler> previousMediaMessageHandler{nullptr};

void recordWaitingRange(QtMsgType type, const QMessageLogContext& context, const QString& message) {
  if (type == QtDebugMsg && QByteArrayView(context.category) == rangeLogCategory) {
    bool valid = false;
    const auto offset = message.section(u' ', -1).toLongLong(&valid);
    if (valid) { waitingRange = offset; }
  } else if (const auto previous = previousMediaMessageHandler.load()) {
    previous(type, context, message);
  }
}

constexpr QByteArrayView initialFixtureOutput = "fragment";
constexpr QByteArrayView finalFixtureOutput = "complete";

ui::Target current(const QSignalSpy& rows) {
  const auto snapshot = qvariant_cast<ui::Presentation>(rows.last().at(0));
  test::require(snapshot && snapshot->items.size() == 1, "Missing owned media torrent");
  return {snapshot->items.front().hash, snapshot->revision};
}
class OwnedRenderer final : public QObject {
public:
  const QUuid id{u"cb7bf591-d64e-45ed-b853-8ad52cfb7b7e"};
  std::vector<QByteArray> calls;
  QUrl mediaUrl;
  bool holdStop = false;
  bool bravia = false;

  bool waitingToReplyToStop() const { return !pendingStop_.isNull(); }
  void replyToStop() {
    if (pendingStop_) { send(*pendingStop_, soap("Stop", false)); }
    pendingStop_.clear();
  }

  explicit OwnedRenderer(bool converted = false, bool alternate = false, bool mpeg2 = false)
      : sink_(mpeg2 ? "video/mpeg" : converted ? "video/mp4" : alternate ? "video/x-mkv" : "unknown/unknown") {
    udp_.setProxy(QNetworkProxy::NoProxy);
    responses_.setProxy(QNetworkProxy::NoProxy);
    http_.setProxy(QNetworkProxy::NoProxy);
    const QHostAddress group("239.255.255.250");
    const auto interface = QNetworkInterface::interfaceFromName("lo");
    test::require(udp_.bind(group, 1900, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint) &&
        udp_.joinMulticastGroup(group, interface) && responses_.bind(QHostAddress::LocalHost, 0) &&
        http_.listen(QHostAddress::LocalHost, 0), "Own the renderer SSDP and HTTP fixture");
    connect(&udp_, &QUdpSocket::readyRead, this, [this] {
      while (udp_.hasPendingDatagrams()) {
        const auto packet = udp_.receiveDatagram();
        if (!packet.data().startsWith("M-SEARCH * HTTP/1.1") || !packet.data().contains("ST: " + type_)) { continue; }
        const auto reply = "HTTP/1.1 200 OK\r\nST: " + type_ + "\r\nUSN: " + udn() + "::" + type_ +
            "\r\nLocation: http://127.0.0.1:" + QByteArray::number(http_.serverPort()) + "/device.xml\r\n\r\n";
        responses_.writeDatagram(reply, packet.senderAddress(), packet.senderPort());
      }
    });
    connect(&http_, &QTcpServer::newConnection, this, [this] {
      while (auto* socket = http_.nextPendingConnection()) {
        auto input = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, this, [this, socket, input] {
          *input += socket->readAll();
          const auto end = input->indexOf("\r\n\r\n");
          if (end < 0) { return; }
          if (input->startsWith("GET /device.xml HTTP/1.1")) { send(*socket, description()); return; }
          const auto headers = input->first(end).toLower();
          const auto length = headers.indexOf("\r\ncontent-length: ");
          const auto action = headers.indexOf("\r\nsoapaction: ");
          if (length < 0 || action < 0) { socket->abort(); return; }
          const auto size = headers.mid(length + 18, headers.indexOf("\r\n", length + 2) - length - 18).toLongLong();
          if (input->size() - end - 4 < size) { return; }
          const auto hash = input->indexOf('#', action);
          const auto quote = input->indexOf('"', hash);
          const auto name = input->mid(hash + 1, quote - hash - 1);
          calls.push_back(name);
          if (name == "SetAVTransportURI") {
            const auto start = input->indexOf("<CurrentURI>", end) + 12;
            mediaUrl = QUrl::fromEncoded(input->mid(start, input->indexOf("</CurrentURI>", start) - start));
          }
          if (name == "Stop" && holdStop) {
            socket->disconnect(this);
            pendingStop_ = socket;
            return;
          }
          send(*socket, soap(name, input->startsWith("POST /cm")));
        });
      }
    });
  }

private:
  const QByteArray sink_;
  QByteArray udn() const { return "uuid:" + id.toString(QUuid::WithoutBraces).toLatin1(); }
  QByteArray description() const {
    const QByteArray names = bravia ? "<friendlyName>BRAVIA Fixture</friendlyName><manufacturer>Sony</manufacturer>"
                                   : "<friendlyName>Fixture Renderer</friendlyName>";
    return "<root xmlns=\"urn:schemas-upnp-org:device-1-0\"><device><deviceType>" + type_ +
        "</deviceType>" + names + "<UDN>" + udn() + "</UDN><serviceList>"
        "<service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType><controlURL>/av</controlURL></service>"
        "<service><serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType><controlURL>/cm</controlURL></service>"
        "</serviceList></device></root>";
  }
  QByteArray soap(const QByteArray& action, bool manager) const {
    QByteArray fields;
    if (action == "GetProtocolInfo") { fields = "<Sink>http-get:*:" + sink_ + ":*</Sink>"; }
    if (action == "PrepareForConnection") { fields = "<ConnectionID>2</ConnectionID><AVTransportID>8</AVTransportID>"; }
    const auto service = manager ? "ConnectionManager:1" : "AVTransport:1";
    return "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body><u:" +
        action + "Response xmlns:u=\"urn:schemas-upnp-org:service:" + service + "\">" + fields +
        "</u:" + action + "Response></s:Body></s:Envelope>";
  }
  void send(QTcpSocket& socket, const QByteArray& body) {
    socket.disconnect(this);
    socket.write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) +
        "\r\nContent-Type: text/xml\r\nConnection: close\r\n\r\n" + body);
    socket.disconnectFromHost();
  }

  const QByteArray type_{"urn:schemas-upnp-org:device:MediaRenderer:1"};
  QUdpSocket udp_;
  QUdpSocket responses_;
  QTcpServer http_;
  QPointer<QTcpSocket> pendingStop_;
};

} // namespace

class MediaHostTests final : public QObject {
  Q_OBJECT
  enum AnalysisFixture {
    TailIndex, AwaitHeader, SampledAudio, LateHeader, GapInHeader, GapBeforeIndex, GapAfterIndex, ResumeAfterProbe
  };
private slots:
  void initTestCase() {
    // The fixture fills Qt's widget picker without involving the platform's
    // external file selection portal.
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
  }

  void savedDeviceIdentity() {
    QTemporaryDir profile;
    QVERIFY(profile.isValid());
    const auto path = profile.path().toStdString();
    auto lease = storage::ProfileLease::acquire(path);
    QVERIFY(lease);
    const auto original = app::loadOrCreateLocalMediaId(*lease);
    QVERIFY(original && !original->isNull());
    auto saved = storage::ConfigFile::load(*lease, "biglybt.config");
    QVERIFY(saved);
    const auto* id = saved->document().find("Plugin.azupnpav.uuid");
    QVERIFY(id && id->type == core::Node::Type::Bytes);
    const auto wire = "uuid:" + original->toString(QUuid::WithoutBraces).toStdString();
    QCOMPARE(id->bytes, std::string_view(wire));
    const auto stable = app::loadOrCreateLocalMediaId(*lease);
    QVERIFY(stable && *stable == *original);

    const QUuid legacy(u"a6426e84-2652-47ed-841c-fb2c1a32e499");
    QVERIFY(saved->document().replaceValue("Plugin.azupnpav.uuid", "41:uuid:" + legacy.toString(QUuid::WithoutBraces).toStdString()));
    QVERIFY(saved->document().replaceValue("original.unknown", "3:abc"));
    QVERIFY(saved->save(*lease));
    const auto expected = saved->document().serialize();
    const auto readLegacy = app::loadOrCreateLocalMediaId(*lease);
    QVERIFY(readLegacy && *readLegacy == legacy);
    auto untouched = storage::ConfigFile::load(*lease, "biglybt.config");
    QVERIFY(untouched && untouched->document().originalBytes() == expected);

    QVERIFY(untouched->document().replaceValue("Plugin.azupnpav.uuid", "7:invalid"));
    QVERIFY(untouched->save(*lease));
    const auto invalid = app::loadOrCreateLocalMediaId(*lease);
    QVERIFY(!invalid && invalid.error().code == storage::ErrorCode::InvalidFormat);
    const auto preserved = storage::ConfigFile::load(*lease, "biglybt.config");
    QVERIFY(preserved && preserved->document().find("Plugin.azupnpav.uuid")->bytes == "invalid");
  }

  void actualSessionOwner() {
    test::OwnedEngineFixture fixture(false);
    for (const auto& file : fixture.files) {
      test::write(fixture.payload + '/' + file.relative, file.expected);
    }
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QSignalSpy media(&bridge, &app::SessionBridge::localMediaReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 10000);
    QVERIFY(bridge.downloadAction({current(rows)}, core::DownloadAction::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 15000);

    const media::MediaDeviceIdentity device{QUuid(u"ddfb9663-ad52-4ab1-a935-ff94f6c6c642"), QStringLiteral("Host fixture")};
    QVERIFY(bridge.startLocalMedia(device, 0, true));
    QTRY_VERIFY2_WITH_TIMEOUT(!bridge.busy() && media.count() == 1,
        messages.isEmpty() ? "" : messages.last().at(0).toString().toUtf8().constData(), 10000);
    const auto http = static_cast<quint16>(media.last().at(1).toUInt());
    const auto udp = static_cast<quint16>(media.last().at(2).toUInt());
    QVERIFY(http != 0 && udp != 0);

    const auto request = [&](quint16 port, const QByteArray& path, const QByteArray& authorization = {}) {
      QTcpSocket socket;
      socket.setProxy(QNetworkProxy::NoProxy);
      socket.connectToHost(QHostAddress::LocalHost, port);
      test::require(QTest::qWaitFor([&] { return socket.state() == QAbstractSocket::ConnectedState; }, 3000),
          "Connect to the actual desktop Host media listener");
      const QByteArray wire = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=16381-16391\r\n" +
          authorization + "\r\n";
      test::require(socket.write(wire) == wire.size(), "Send an owned media request");
      QByteArray received;
      test::require(QTest::qWaitFor([&] {
        received += socket.readAll();
        return socket.state() == QAbstractSocket::UnconnectedState;
      }, 5000), "Wait for the desktop worker to pump its media response");
      return received;
    };
    const auto path = "/Content/" + current(rows).hash.toLatin1() + "-0.bin";
    QVERIFY(request(http, path).startsWith("HTTP/1.1 404 "));
    const auto attempt = [&] {
      if (!bridge.busy() && media.count() < 2) {
        QVERIFY(bridge.publishLocalMediaFile(current(rows), 0));
      }
    };
    // The retained startup row may still be waiting for the first check alert.
    QElapsedTimer deadline;
    deadline.start();
    while (media.count() < 2 && deadline.elapsed() < 15000) {
      attempt();
      QTest::qWait(150);
    }
    QTRY_VERIFY2_WITH_TIMEOUT(!bridge.busy() && media.count() >= 2,
        messages.isEmpty() ? "" : messages.last().at(0).toString().toUtf8().constData(), 3000);
    QCOMPARE(media.last().at(3).toByteArray(), "http://127.0.0.1:" + QByteArray::number(http) + path);
    const auto answer = request(http, path);
    QVERIFY(answer.startsWith("HTTP/1.1 206 "));
    QVERIFY(answer.endsWith(fixture.files.front().expected.mid(16381, 11)));

    QSignalSpy embedded(&bridge, &app::SessionBridge::embeddedMediaReady);
    QVERIFY(bridge.playEmbeddedMedia(current(rows), 0));
    bridge.stopEmbeddedMedia();
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 5000);
    QCOMPARE(embedded.count(), 0);
    QVERIFY(bridge.playEmbeddedMedia(current(rows), 0));
    QTRY_COMPARE_WITH_TIMEOUT(embedded.count(), 1, 5000);
    QVERIFY(bridge.activateEmbeddedMedia(embedded.first().at(2).toULongLong()));
    const auto source = embedded.first().at(0).toUrl();
    QVERIFY(source.isValid() && source.host() == u"127.0.0.1" && source.port() > 0 && source.port() != http);
    const auto privatePort = static_cast<quint16>(source.port());
    const auto authorization = "Authorization: Basic " +
        (source.userName() + u':' + source.password()).toUtf8().toBase64() + "\r\n";
    QVERIFY(request(privatePort, path).startsWith("HTTP/1.1 401 "));
    QVERIFY(bridge.playEmbeddedMedia(current(rows), 1));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 5000);
    QCOMPARE(embedded.count(), 1);
    QCOMPARE(request(privatePort, source.path().toLatin1(), authorization), answer);
    QVERIFY(bridge.stopLocalMedia());
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 5000);
    QCOMPARE(request(privatePort, source.path().toLatin1(), authorization), answer);
    bridge.stopEmbeddedMedia();
    QTcpSocket expired;
    expired.setProxy(QNetworkProxy::NoProxy);
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
      expired.abort();
      expired.connectToHost(QHostAddress::LocalHost, privatePort);
      expired.waitForConnected(50);
      return expired.error() == QAbstractSocket::ConnectionRefusedError;
    })(), 3000);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
    QVERIFY(closed.last().at(1).toBool() && closed.last().at(2).toBool());
    QVERIFY(storage::ProfileLease::acquire(fixture.native()));
    QTcpSocket stopped;
    stopped.setProxy(QNetworkProxy::NoProxy);
    stopped.connectToHost(QHostAddress::LocalHost, http);
    QTRY_VERIFY_WITH_TIMEOUT(stopped.error() == QAbstractSocket::ConnectionRefusedError, 3000);
  }

  void embeddedControls() {
    ui::LibraryWindow window;
    app::SessionBridge bridge;
    app::bindLocalMediaControls(window, bridge);
    auto* player = window.findChild<QDialog*>("embedded-media-player");
    if (!player) { QSKIP("Build with the optional mpv library to exercise the embedded player"); }

    QByteArray movie("YUV4MPEG2 W64 H48 F25:1 Ip A1:1 C420jpeg\n");
    const QByteArray frame = "FRAME\n" + QByteArray(64 * 48, char(100)) + QByteArray(64 * 48 / 2, char(128));
    for (int i = 0; i < 250; ++i) { movie += frame; }
    test::OwnedEngineFixture fixture(true, false, movie + movie);
    for (const auto& file : fixture.files) { test::write(fixture.payload + '/' + file.relative, file.expected); }
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy ready(&bridge, &app::SessionBridge::embeddedMediaReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 10000);
    QVERIFY(bridge.downloadAction({current(rows)}, core::DownloadAction::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 15000);
    // Startup may report the library row before the engine's recheck finishes.
    QElapsedTimer deadline;
    deadline.start();
    while (ready.isEmpty() && deadline.elapsed() < 10000) {
      if (!bridge.busy()) { emit window.embeddedMediaRequested(current(rows), 0); }
      QTest::qWait(150);
    }
    QCOMPARE(ready.count(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(player->isVisible(), 5000);
    auto* surface = player->findChild<QWidget*>("embedded-video");
    auto* pause = player->findChild<QPushButton*>("embedded-play-pause");
    auto* seek = player->findChild<QSlider*>("embedded-seek");
    auto* playbackTime = player->findChild<QLabel*>("embedded-playback-time");
    QVERIFY(surface && pause && seek && playbackTime);
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
      const auto image = surface->grab().toImage();
      const auto sample = image.pixelColor(image.width() / 2, image.height() / 2);
      return sample.red() > 75 && sample.red() < 130;
    })(), 5000);
    QVERIFY(pause->isEnabled());
    emit window.embeddedMediaRequested(current(rows), 2);
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 5000);
    QVERIFY(player->isVisible() && pause->isEnabled());
    QCOMPARE(ready.count(), 1);
    const auto unreadable = fixture.payload + '/' + fixture.files.back().relative;
    const auto original = unreadable + QStringLiteral(".original");
    QVERIFY(QFile::rename(unreadable, original));
    test::write(unreadable, fixture.files.back().expected);
    auto* notice = window.findChild<QLabel*>("classic-client-status");
    QVERIFY(notice);
    emit window.embeddedMediaRequested(current(rows), 1);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(notice->text().contains(u"Could not read or decode"), 5000);
    QVERIFY(player->isVisible() && pause->isEnabled());
    QCOMPARE(player->windowTitle(), QStringLiteral("first.bin"));
    QVERIFY(QFile::remove(unreadable) && QFile::rename(original, unreadable));
    pause->click();
    QTRY_COMPARE(pause->text(), QStringLiteral("Play"));
    QVERIFY(seek->isEnabled());
    seek->setValue(seek->maximum() / 2);
    QTRY_VERIFY_WITH_TIMEOUT(playbackTime->text().startsWith(u"0:00:05 /"), 5000);
    pause->click();
    QTRY_COMPARE(pause->text(), QStringLiteral("Pause"));
    const auto subtitle = fixture.root.filePath(QStringLiteral("owned-subtitle.srt"));
    test::write(subtitle, "1\n00:00:05,000 --> 00:00:10,000\nGenerated subtitle\n");
    auto* add = player->findChild<QPushButton*>("embedded-add-subtitle");
    auto* tracks = player->findChild<QComboBox*>("embedded-subtitle-tracks");
    QVERIFY(add && tracks);
    add->click();
    QPointer<QFileDialog> picker = player->findChild<QFileDialog*>();
    QVERIFY(picker && picker->isVisible());
    QTRY_VERIFY_WITH_TIMEOUT(playbackTime->text().startsWith(u"0:00:06 /"), 2500);
    QVERIFY(picker && picker->isVisible());
    auto* filename = picker->findChild<QLineEdit*>("fileNameEdit");
    QVERIFY(filename);
    filename->setText(subtitle);
    QTRY_VERIFY(picker->selectedFiles().contains(subtitle));
    static_cast<QDialog*>(picker.data())->accept();
    QTRY_COMPARE_WITH_TIMEOUT(tracks->currentIndex(), 1, 2000);
    emit window.embeddedMediaRequested(current(rows), 0);
    QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 3, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(player->isVisible() && pause->isEnabled() &&
        playbackTime->text().startsWith(u"0:00:00 /"), 3000);
    bridge.stopEmbeddedMedia();
    QVERIFY(!pause->isEnabled());
    const auto stoppedTime = playbackTime->text();
    QTest::qWait(1200);
    QCOMPARE(playbackTime->text(), stoppedTime);
    player->close();
    QVERIFY(!player->isVisible());
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
  }

  void embeddedSeekIntoUnfinishedTorrent() {
    ui::LibraryWindow window;
    app::SessionBridge bridge;
    app::bindLocalMediaControls(window, bridge);
    auto* player = window.findChild<QDialog*>("embedded-media-player");
    if (!player) { QSKIP("Build with the optional mpv library to exercise the embedded player"); }

    QByteArray movie("YUV4MPEG2 W64 H48 F25:1 Ip A1:1 C420jpeg\n");
    const QByteArray frame = "FRAME\n" + QByteArray(64 * 48, char(100)) + QByteArray(64 * 48 / 2, char(128));
    const QByteArray marker = "FRAME\n" + QByteArray(64 * 48, char(180)) + QByteArray(64 * 48 / 2, char(128));
    const auto withheld = static_cast<int>((movie.size() + 125 * frame.size()) / 16384);
    for (int i = 0; i < 250; ++i) { movie += i >= 120 && i < 134 ? marker : frame; }
    test::OwnedEngineFixture fixture(false, false, movie, 0, false, withheld);
    auto incomplete = movie;
    incomplete[withheld * 16384] ^= 1;
    test::write(fixture.payload + '/' + fixture.files.front().relative, incomplete);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy ready(&bridge, &app::SessionBridge::embeddedMediaReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 10000);
    QVERIFY(bridge.downloadAction({current(rows)}, core::DownloadAction::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 15000);
    QElapsedTimer deadline;
    deadline.start();
    while (ready.isEmpty() && deadline.elapsed() < 10000) {
      if (!bridge.busy()) { emit window.embeddedMediaRequested(current(rows), 0); }
      QTest::qWait(150);
    }
    QCOMPARE(ready.count(), 1);
    auto* surface = player->findChild<QWidget*>("embedded-video");
    auto* pause = player->findChild<QPushButton*>("embedded-play-pause");
    auto* seek = player->findChild<QSlider*>("embedded-seek");
    QVERIFY(surface && pause && seek);
    const auto brightness = [&] {
      const auto frame = surface->grab().toImage();
      return frame.pixelColor(frame.width() / 2, frame.height() / 2).red();
    };
    QTRY_VERIFY_WITH_TIMEOUT(pause->isEnabled() && seek->isEnabled() &&
        brightness() > 75 && brightness() < 130, 8000);
    pause->click();
    QTRY_COMPARE(pause->text(), QStringLiteral("Play"));
    seek->setValue(seek->maximum() / 2);
    QTest::qWait(550);
    QVERIFY(player->isVisible());
    QVERIFY(brightness() < 150);
    fixture.releaseDelayedPiece();
    QTRY_VERIFY_WITH_TIMEOUT(brightness() > 150, 10000);
    player->close();
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
  }

  void realRendererWithTorrentSource() {
    const auto rendererName = qEnvironmentVariable("BIGLYBTC_TEST_LOCAL_RENDERER");
    if (rendererName.isEmpty()) { QSKIP("Run with the private local renderer fixture"); }
    const auto movie = test::read(qEnvironmentVariable("BIGLYBTC_TEST_LOCAL_RENDERER_MEDIA"));
    QVERIFY(!movie.isEmpty());
    test::OwnedEngineFixture fixture(false, false, movie);
    test::write(fixture.payload + '/' + fixture.files.front().relative, movie);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy media(&bridge, &app::SessionBridge::localMediaReady);
    QSignalSpy devices(&bridge, &app::SessionBridge::mediaRenderersReady);
    QSignalSpy playback(&bridge, &app::SessionBridge::mediaPlaybackReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 10000);
    QVERIFY(bridge.downloadAction({current(rows)}, core::DownloadAction::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 15000);
    QVERIFY(bridge.startLocalMedia({{}, QStringLiteral("BiglyBTC generated torrent source")}, 0, false,
        app::LocalMediaInterface{QStringLiteral("lo"), QStringLiteral("127.0.0.1")}));
    QTRY_COMPARE_WITH_TIMEOUT(media.count(), 1, 5000);
    QVERIFY(bridge.findLocalMediaRenderers());
    QUuid device;
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
      if (devices.isEmpty() || devices.last().at(1).toBool()) { return false; }
      const auto catalogue = qvariant_cast<ui::MediaRenderers>(devices.last().at(2));
      device = catalogue.key(rendererName);
      return !device.isNull();
    })(), 10000);
    QVERIFY(bridge.playLocalMediaOnRenderer(current(rows), 0, device));
    QTRY_VERIFY_WITH_TIMEOUT(!playback.isEmpty() &&
        qvariant_cast<ui::MediaPlaybackState>(playback.last().at(1)) == ui::MediaPlaybackState::Playing, 10000);
    QVERIFY(bridge.stopLocalMediaPlayback());
    QTRY_VERIFY_WITH_TIMEOUT(qvariant_cast<ui::MediaPlaybackState>(playback.last().at(1)) ==
        ui::MediaPlaybackState::Stopped, 5000);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 20000);
  }

  void rendererCatalogueUsesLateNetworkName() {
    const QHostAddress local(QHostAddress::LocalHost);
    const auto endpoint = media::MediaLanEndpoint::fromInterface(QNetworkInterface::interfaceFromName("lo").index(), local);
    OwnedRenderer renderer;
    QUdpSocket responder;
    responder.setProxy(QNetworkProxy::NoProxy);
    QVERIFY(endpoint && responder.bind(local, 0, QUdpSocket::DontShareAddress));
    media::MediaContentServer server(std::weak_ptr<engine::PersistentSession>{});
    media::MediaContentServer::Limits limits;
    limits.clientNamePort = responder.localPort();
    QVERIFY(server.configureDevice({QUuid::createUuid(), QStringLiteral("Owned media server")}) &&
        server.configureLan(*endpoint) && server.start(0, limits));
    app::MediaRendererSession playback(server, {});
    QVERIFY(playback.find());
    ui::MediaRenderers devices;
    const auto label = [&] {
      if (auto update = playback.takeCatalogue()) { devices = std::move(*update); }
      return devices.value(renderer.id);
    };
    QTRY_COMPARE_WITH_TIMEOUT(label(), QStringLiteral("Fixture Renderer"), 6000);

    QTcpSocket client;
    client.setProxy(QNetworkProxy::NoProxy);
    client.connectToHost(local, server.port());
    QTRY_COMPARE(client.state(), QAbstractSocket::ConnectedState);
    const auto request = "GET /RootDevice.xml HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(server.port()) +
        "\r\nUser-Agent: Linux/2.6 UPnP/1.0 DLNADOC/1.50\r\n\r\n";
    QCOMPARE(client.write(request), request.size());
    QTRY_VERIFY_WITH_TIMEOUT(responder.hasPendingDatagrams(), 1500);
    const auto lookup = responder.receiveDatagram();
    QCOMPARE(label(), QStringLiteral("Fixture Renderer"));
    const auto response = test::netbiosNameReply(lookup.data(), "FIXTURE-PLAYER");
    QVERIFY(!response.isEmpty());
    QCOMPARE(responder.writeDatagram(response, lookup.senderAddress(), lookup.senderPort()), response.size());
    QTRY_COMPARE_WITH_TIMEOUT(label(), QStringLiteral("Fixture Renderer (FIXTURE-PLAYER)"), 1500);
  }

  void rendererRangeInput_data() {
    QTest::addColumn<bool>("cancel");
    QTest::addColumn<bool>("fragmented");
    QTest::addColumn<bool>("activity");
    QTest::newRow("tail-resumes") << false << false << false;
    QTest::newRow("tail-cancels") << true << false << false;
    QTest::newRow("fragmented-source-expires") << false << true << false;
    QTest::newRow("fragmented-source-cancels") << true << true << false;
    QTest::newRow("fragmented-ranges-keep-alive") << false << true << true;
  }

  void rendererRangeInput() {
    using Playback = ui::MediaPlaybackState;
    using Mode = engine::NetworkMode;
    using Code = storage::ErrorCode;
    QFETCH(bool, cancel);
    QFETCH(bool, fragmented);
    QFETCH(bool, activity);
    const auto source = qEnvironmentVariable(fragmented ? "BIGLYBTC_TEST_RANGE_PROGRESSIVE_INPUT" : "BIGLYBTC_TEST_RANGE_INPUT");
    if (!activity && source.isEmpty()) { QSKIP("Run with a generated MP4 and the pinned FFmpeg"); }
    constexpr qsizetype pieceBytes = 16384;
    const auto bytes = activity ? QByteArray(pieceBytes + 13, 'v') : test::read(source);
    QVERIFY(bytes.size() > pieceBytes);
    const auto piece = (bytes.size() - 1) / pieceBytes;
    const auto missing = activity ? std::nullopt : std::optional{static_cast<int>(piece)};
    test::OwnedEngineFixture fixture(false, false, bytes, 0, true, missing, {}, QStringLiteral("sample.mp4"));
    auto incomplete = bytes;
    if (missing) { incomplete[piece * pieceBytes] ^= 1; }
    test::write(fixture.payload + '/' + fixture.files.front().relative, incomplete);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease && fixture.hash);
    auto created = engine::PersistentSession::create(engine::AccountingIdentity{701, 702, 703});
    QVERIFY(created);
    std::shared_ptr<engine::PersistentSession> session = std::move(*created);
    engine::NetworkPolicy policy;
    policy.mode = Mode::IsolatedLoopback;
    QVERIFY(session->configureNetwork(policy) && session->startIdle(*lease));
    QVERIFY(session->startManaged(*lease, {*fixture.hash, 0, true, false}));
    const auto pollEngine = [&] { test::require(bool(session->poll()), "Poll the owned MP4 source"); };
    std::optional<engine::PersistentSession::VerifiedFileSelection> selection;
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
      pollEngine();
      const auto file = session->selectVerifiedFile(*fixture.hash, 0);
      if (file) { selection = *file; }
      return selection.has_value();
    })(), 10000);

    OwnedRenderer renderer(true);
    const auto endpoint = media::MediaLanEndpoint::fromInterface(QNetworkInterface::interfaceFromName("lo").index(),
        QHostAddress::LocalHost);
    QVERIFY(endpoint);
    media::MediaContentServer server(session);
    media::MediaContentServer::Limits limits;
    if (activity) { limits.sourceTimeout = std::chrono::milliseconds(450); }
    QVERIFY(server.configureLan(*endpoint) && server.start(0, limits));
    app::MediaRendererSession playback(server, session);
    QVERIFY(playback.find());
    std::optional<ui::MediaRenderers> catalogue;
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
      if (!catalogue) { catalogue = playback.takeCatalogue(); }
      return catalogue.has_value();
    })(), 6000);
    QVERIFY(catalogue->contains(renderer.id));

    media::FfmpegProgram ffmpeg{qEnvironmentVariable("BIGLYBTC_TEST_CONVERT_FFMPEG"),
        QByteArray::fromHex(qgetenv("BIGLYBTC_TEST_CONVERT_SHA256"))};
    if (activity) {
      ffmpeg.executable = QString::fromLocal8Bit(BIGLYBTC_TEST_RANGE_ACTIVITY_FIXTURE);
      QFile binary(ffmpeg.executable);
      QCryptographicHash digest(QCryptographicHash::Sha256);
      QVERIFY(binary.open(QIODevice::ReadOnly) && digest.addData(&binary));
      ffmpeg.sha256 = digest.result();
    }
    auto job = media::genericRendererJob(ffmpeg, media::GenericRendererProfile::H264_720p);
    QVERIFY(job);
    job->input = media::FfmpegContainer::Mp4;
    if (fragmented) {
      *job = media::FfmpegJob{};
      job->program = ffmpeg;
      job->input = job->output = media::FfmpegContainer::Mp4;
      job->deadline = activity ? std::chrono::milliseconds(2500) : std::chrono::seconds(8);
      job->fragmentMp4 = true;
      job->timeout = media::FfmpegTimeout::Inactivity;
    }
    waitingRange = -1;
    previousMediaMessageHandler = qInstallMessageHandler(recordWaitingRange);
    const auto previousFilter = QLoggingCategory::installFilter([](QLoggingCategory* category) {
      if (QByteArrayView(category->categoryName()) == rangeLogCategory) { category->setEnabled(QtDebugMsg, true); }
    });
    auto restoreLog = qScopeGuard([&] {
      QLoggingCategory::installFilter(previousFilter);
      qInstallMessageHandler(previousMediaMessageHandler.load());
    });
    const auto started = playback.play(renderer.id, *selection, &*job);
    QVERIFY2(started, started ? "" : qPrintable(started.error()));
    auto state = Playback::Preparing;
    const auto poll = [&] {
      pollEngine();
      server.poll();
      if (const auto next = playback.takeState()) { state = *next; }
    };
    const auto& [owner, hash, admission, file] = *selection;
    const engine::PersistentSession::FileChannelSeek seek{owner, hash, admission, file,
        static_cast<std::uint64_t>(piece * pieceBytes), 0, 1, 1, 0};
    if (!activity) {
      QVERIFY(QTest::qWaitFor([&] { poll(); return waitingRange >= piece * pieceBytes; }, 10000));
      const auto reserved = session->seekFileChannel(seek);
      QVERIFY(!reserved && reserved.error().code == Code::Busy);
    }
    if (fragmented) {
      QTRY_VERIFY_WITH_TIMEOUT(([&] { poll(); return state == Playback::Playing; })(), 3000);
      QVERIFY(renderer.mediaUrl.path().startsWith(u"/Content/transcoded-"));
    } else {
      QCOMPARE(state, Playback::Preparing);
      QVERIFY(renderer.calls.empty());
    }

    if (activity) {
      QTcpSocket client;
      client.setProxy(QNetworkProxy::NoProxy);
      client.connectToHost(QHostAddress::LocalHost, server.port());
      QTRY_COMPARE(client.state(), QAbstractSocket::ConnectedState);
      const auto request = "GET " + renderer.mediaUrl.path().toLatin1() + " HTTP/1.1\r\nHost: 127.0.0.1:" +
          QByteArray::number(server.port()) + "\r\n\r\n";
      QCOMPARE(client.write(request), request.size());
      QByteArray response;
      QVERIFY(QTest::qWaitFor([&] {
        poll();
        response += client.readAll();
        return client.state() == QAbstractSocket::UnconnectedState;
      }, 8500));
      QCOMPARE(state, Playback::Playing);
      QVERIFY(response.contains(initialFixtureOutput) && response.contains(finalFixtureOutput) && response.endsWith("0\r\n\r\n"));
      QVERIFY(playback.stop());
      QTRY_VERIFY_WITH_TIMEOUT(([&] { poll(); return state == Playback::Stopped; })(), 6000);
    } else if (cancel || fragmented) {
      if (cancel && fragmented) { renderer.holdStop = true; }
      if (cancel) { QVERIFY(playback.stop()); }
      if (cancel && fragmented) {
        QVERIFY(QTest::qWaitFor([&] { poll(); return renderer.waitingToReplyToStop(); }, 1500));
        QCOMPARE(state, Playback::Stopping);
        const auto released = session->seekFileChannel(seek);
        QVERIFY(released && released->scheduledPieces == 1);
        QVERIFY(session->closeFileChannel(owner, hash, admission));
        renderer.replyToStop();
      }
      const auto expected = cancel ? Playback::Stopped : Playback::Failed;
      QTRY_VERIFY_WITH_TIMEOUT(([&] { poll(); return state == expected; })(), 10000);
      const auto released = session->seekFileChannel(seek);
      QVERIFY(released && released->scheduledPieces == 1);
      QVERIFY(session->closeFileChannel(owner, hash, admission));
      if (cancel && !fragmented) { QVERIFY(renderer.calls.empty() && renderer.mediaUrl.isEmpty()); }
      if (cancel) { QVERIFY(playback.failure().isEmpty()); }
      if (fragmented) {
        if (!cancel) { QVERIFY(!playback.failure().isEmpty()); }
        QCOMPARE(renderer.calls.back(), QByteArray("ConnectionComplete"));
      }
    } else {
      fixture.releaseDelayedPiece();
      QVERIFY(QTest::qWaitFor([&] { poll(); return fixture.ready(); }, 3000));
      const auto receiver = session->tcpListenPort();
      QVERIFY(receiver);
      fixture.connectSeedTo(*receiver);
      QVERIFY(QTest::qWaitFor([&] {
        poll();
        return std::ranges::any_of(session->managedDownloads(), [&](const auto& download) {
          return download.hash == hash && download.complete;
        });
      }, 10000));
      QVERIFY2(QTest::qWaitFor([&] { poll(); return state == Playback::Playing || state == Playback::Failed; }, 30000) &&
          state == Playback::Playing, qPrintable(playback.failure()));
      QVERIFY(renderer.mediaUrl.path().startsWith(u"/Content/transcoded-"));
      QVERIFY(playback.stop());
      QTRY_VERIFY_WITH_TIMEOUT(([&] { poll(); return state == Playback::Stopped; })(), 6000);
    }
    server.stop();
    const auto closed = session->close(std::chrono::steady_clock::now() + std::chrono::seconds(5));
    QVERIFY(closed.sessionJoined && closed.retirement.storageReleased && !closed.checkpointFailure);
  }

  void desktopControls_data() {
    QTest::addColumn<bool>("lan");
    QTest::addColumn<int>("profile");
    QTest::newRow("loopback") << false << 0;
    QTest::newRow("selected-interface") << true << 0;
    QTest::newRow("renderer-mime-alternative") << true << -1;
    if (!qEnvironmentVariableIsEmpty("BIGLYBTC_TEST_CONVERT_INPUT")) {
      const auto profile = qEnvironmentVariableIntValue("BIGLYBTC_TEST_CONVERT_LIMIT");
      if (qEnvironmentVariableIsSet("BIGLYBTC_TEST_CONVERT_MPEG2") && profile == 720) {
        QTest::newRow("converted-mpeg2-720p") << true << 720;
      } else if (qEnvironmentVariableIsSet("BIGLYBTC_TEST_CONVERT_MPEG2") && profile == 1080) {
        QTest::newRow("converted-mpeg2-1080p") << true << 1080;
      } else if (profile == 2) { QTest::newRow("converted-stream") << true << 2; }
      else if (profile == 480) { QTest::newRow("converted-480p") << true << 480; }
      else if (profile == 720) { QTest::newRow("converted-720p") << true << 720; }
      else if (profile == 1080) { QTest::newRow("converted-1080p") << true << 1080; }
      else { QTest::newRow("converted-media") << true << 1; }
    }
  }

  void mediaInformation_data() {
    QTest::addColumn<int>("kind");
    QTest::newRow("tail-index-with-unverified-middle") << int(TailIndex);
    QTest::newRow("cancel-on-refused-close") << int(AwaitHeader);
    QTest::newRow("sampled-duration-and-file-selection") << int(SampledAudio);
    QTest::newRow("verified-larger-head-with-missing-tail") << int(LateHeader);
    QTest::newRow("verified-tail-with-gap-in-first-header") << int(GapInHeader);
    QTest::newRow("verified-index-with-gap-between-head-and-tail") << int(GapBeforeIndex);
    QTest::newRow("verified-index-with-gaps-on-both-sides") << int(GapAfterIndex);
    QTest::newRow("resume-probing-after-a-piece-arrives") << int(ResumeAfterProbe);
  }

  void mediaInformation() {
    QFETCH(int, kind);
    const bool cancel = kind == AwaitHeader;
    const bool audio = kind == SampledAudio;
    const bool resume = kind == ResumeAfterProbe;
    const auto executable = qEnvironmentVariable("BIGLYBTC_TEST_MEDIA_INFO");
    const char* fixturePath = "BIGLYBTC_TEST_MEDIA_INFO_INPUT";
    if (audio) { fixturePath = "BIGLYBTC_TEST_MEDIA_INFO_AUDIO"; }
    if (kind == LateHeader) { fixturePath = "BIGLYBTC_TEST_MEDIA_INFO_LATER_HEADER"; }
    if (kind == GapBeforeIndex) { fixturePath = "BIGLYBTC_TEST_MEDIA_INFO_SINGLE_GAP"; }
    if (kind == GapAfterIndex) { fixturePath = "BIGLYBTC_TEST_MEDIA_INFO_PARTIAL_TAIL"; }
    if (resume) { fixturePath = "BIGLYBTC_TEST_MEDIA_INFO_RESUME"; }
    const auto source = qEnvironmentVariable(fixturePath);
    if (executable.isEmpty() || source.isEmpty()) { QSKIP("Requires a pinned MediaInfo and generated media"); }
    const auto media = test::read(source);
    if (kind == GapBeforeIndex || kind == GapAfterIndex) { QCOMPARE(media.size(), 256 * 1024); }
    else { QVERIFY(media.size() > 512 * 1024); }
    if (resume) { QVERIFY(media.size() > 32 * 1024 * 1024); }
    constexpr int pieceBytes = 16384;
    qsizetype absentOffset = media.size() / 2;
    if (cancel) { absentOffset = 0; }
    if (kind == LateHeader) { absentOffset = media.size() - 1; }
    if (kind == GapInHeader) { absentOffset = 96 * 1024; }
    if (resume) { absentOffset = 64 * 1024; }
    const auto missing = audio ? std::nullopt : std::optional{static_cast<int>(absentOffset / pieceBytes)};
    std::optional<int> secondMissing;
    if (kind == GapAfterIndex) { secondMissing = static_cast<int>((media.size() - 1) / pieceBytes); }
    if (resume) { secondMissing = 96 * 1024 / pieceBytes; }
    test::OwnedEngineFixture fixture(audio, false, audio ? media + media : media, 0, true, missing, secondMissing);
    for (const auto& file : fixture.files) {
      auto content = file.expected;
      if (missing) { content[*missing * pieceBytes] ^= 1; }
      if (secondMissing) { content[*secondMissing * pieceBytes] ^= 1; }
      test::write(fixture.payload + '/' + file.relative, content);
    }
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    ui::LibraryWindow window;
    app::SessionBridge bridge;
    app::bindLocalMediaControls(window, bridge, {}, {}, app::LocalMediaProgram{
        executable, QByteArray::fromHex(qgetenv("BIGLYBTC_TEST_MEDIA_INFO_SHA256"))});
    connect(&bridge, &app::SessionBridge::busyChanged, &window, &ui::LibraryWindow::setBusy);
    connect(&bridge, &app::SessionBridge::columnLayoutSessionReady, &window, &ui::LibraryWindow::beginColumnLayoutSession);
    connect(&bridge, &app::SessionBridge::snapshotReady, &window, &ui::LibraryWindow::setPresentation);
    connect(&bridge, &app::SessionBridge::detailsReady, &window, &ui::LibraryWindow::setDetails);
    connect(&window, &ui::LibraryWindow::detailsRequested, &bridge, &app::SessionBridge::details);
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy reports(&bridge, &app::SessionBridge::mediaAnalysisReady);
    window.show();
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 10000);
    QVERIFY(bridge.downloadAction({current(rows)}, core::DownloadAction::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 15000);
    auto& downloads = audio ? window.completeTable() : window.incompleteTable();
    QTRY_COMPARE_WITH_TIMEOUT(downloads.model()->rowCount(), 1, 10000);
    downloads.selectRow(0);
    QTRY_VERIFY(window.filesAction().isEnabled());
    window.filesAction().trigger();
    auto& files = window.filesTable();
    QTRY_VERIFY(!bridge.busy() && files.model()->rowCount() == static_cast<int>(fixture.files.size()));

    QTemporaryDir sampleDirectory;
    const auto inheritedTemp = qgetenv("TMPDIR");
    const auto restoreTemp = qScopeGuard([&] {
      if (resume) {
        if (inheritedTemp.isNull()) { qunsetenv("TMPDIR"); }
        else { qputenv("TMPDIR", inheritedTemp); }
      }
    });
    if (resume) {
      QVERIFY(sampleDirectory.isValid());
      QVERIFY(qputenv("TMPDIR", QFile::encodeName(sampleDirectory.path())));
    }
    const auto openInformation = [&](int row) {
      files.selectRow(row);
      bool requested = false;
      QTimer::singleShot(0, &window, [&] {
        if (auto* popup = window.findChild<QMenu*>("files-priority-context")) {
          if (auto* action = popup->findChild<QAction*>("files-media-information")) {
            requested = true;
            action->trigger();
          }
          popup->close();
        }
      });
      const auto point = files.visualRect(files.model()->index(row, 0)).center();
      QMetaObject::invokeMethod(&files, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, point));
      return requested;
    };
    QVERIFY(QTest::qWaitFor([&] { return openInformation(0); }, 5000));
    QPointer dialog(window.findChild<QDialog*>("media-information"));
    QVERIFY(dialog);
    auto* report = dialog->findChild<QPlainTextEdit*>("media-information-report");
    QVERIFY(report);
    if (resume) {
#ifdef __linux__
      QFile sample;
      const auto openSample = [&] {
        if (sample.isOpen()) { return true; }
        const QDir root(sampleDirectory.path());
        const auto children = root.entryList({QStringLiteral("biglybtc-media-info-*")}, QDir::Dirs);
        if (children.size() != 1) { return false; }
        sample.setFileName(root.filePath(children.front() + QStringLiteral("/sample.media")));
        return sample.open(QIODevice::ReadOnly | QIODevice::Unbuffered);
      };
      const auto staged = [&](qint64 offset, QByteArrayView expected) {
        return openSample() && sample.seek(offset) && sample.read(expected.size()) == expected;
      };
      const auto tailLimit = media.size() - 16 * 1024 * 1024;
      constexpr qint64 lateHead = 96 * 1024 - 16;
      const QByteArrayView suffixMarker("biglybtc-suffix!");
      const QByteArrayView prefixMarker("biglybtc-prefix!");
      QCOMPARE(QByteArrayView(media).sliced(tailLimit, suffixMarker.size()), suffixMarker);
      QCOMPARE(QByteArrayView(media).sliced(lateHead, prefixMarker.size()), prefixMarker);
      QTRY_VERIFY_WITH_TIMEOUT(staged(tailLimit, suffixMarker), 100000);
      QCOMPARE(reports.count(), 0);
      // The kept-open reader cannot generate a close event for this probe.
      const int watch = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
      QVERIFY(watch >= 0);
      const auto closeWatch = qScopeGuard([&] { ::close(watch); });
      QVERIFY(::inotify_add_watch(watch, QFile::encodeName(sample.fileName()).constData(),
          IN_MODIFY | IN_CLOSE_NOWRITE) >= 0);
      bool written = false, probed = false;
      const auto sampledAfterWrite = [&] {
        char records[4096];
        const auto count = ::read(watch, records, sizeof(records));
        for (qsizetype offset = 0; offset + qsizetype(sizeof(inotify_event)) <= count;) {
          inotify_event event{};
          std::memcpy(&event, records + offset, sizeof(event));
          offset += qsizetype(sizeof(event)) + event.len;
          if (event.mask & IN_MODIFY) { written = true; probed = false; }
          if (written && (event.mask & IN_CLOSE_NOWRITE)) { probed = true; }
        }
        return probed;
      };
      fixture.releaseDelayedPiece();
      QTRY_VERIFY_WITH_TIMEOUT(staged(lateHead, prefixMarker), 10000);
      QTRY_VERIFY_WITH_TIMEOUT(sampledAfterWrite(), 10000);
      QCOMPARE(reports.count(), 0);
      QVERIFY(test::read(fixture.payload + '/' + fixture.files.front().relative) != media);
      fixture.releaseDelayedPiece();
#else
      QSKIP("The stalled-probe regression observes child file reads on Linux");
#endif
    }
    if (cancel) {
      QTest::qWait(200);
      QCOMPARE(reports.count(), 0);
      dialog->close();
      QTRY_VERIFY(dialog.isNull());
      QVERIFY(QTest::qWaitFor([&] { return openInformation(0); }, 5000));
      dialog = window.findChild<QDialog*>("media-information");
      QVERIFY(dialog);
      QTest::qWait(200);
      QCOMPARE(reports.count(), 0);
      const auto journal = fixture.profile + "/BiglyBTC.category-delete.config";
      test::write(journal, "owned checkout guard marker");
      QSignalSpy refused(&bridge, &app::SessionBridge::recoveryCloseOffered);
      QVERIFY(bridge.closeSession());
      QTRY_COMPARE_WITH_TIMEOUT(refused.count(), 1, 5000);
      QTRY_VERIFY(dialog.isNull());
      QVERIFY(QFile::remove(journal));
    } else {
      QTRY_COMPARE_WITH_TIMEOUT(reports.count(), 1, 12000);
      QVERIFY2(reports.last().at(4).toString().isEmpty(), qPrintable(reports.last().at(4).toString()));
      QVERIFY(reports.last().at(3).toBool());
      QVERIFY(!report->toPlainText().contains("Duration:"));
      if (audio) {
        const auto firstTitle = reports.last().at(1).toString();
        QVERIFY(report->toPlainText().contains("Format: MPEG Audio"));
        const auto tracks = reports.last().at(2).toJsonArray();
        QVERIFY(!tracks.first().toObject().value("Duration").toString().isEmpty());
        QVERIFY(QTest::qWaitFor([&] { return openInformation(1); }, 5000));
        QTRY_VERIFY(dialog.isNull());
        dialog = window.findChild<QDialog*>("media-information");
        QVERIFY(dialog);
        QTRY_COMPARE_WITH_TIMEOUT(reports.count(), 2, 12000);
        QVERIFY(reports.last().at(4).toString().isEmpty());
        QVERIFY(reports.last().at(1).toString() != firstTitle);
      } else {
        QVERIFY(report->toPlainText().contains("Format: AVC"));
        QVERIFY(report->toPlainText().contains("Format: AAC"));
        QVERIFY(report->toPlainText().contains("Width: 1536"));
        const auto stored = test::read(fixture.payload + '/' + fixture.files.front().relative);
        if (resume) { QVERIFY(stored == media); }
        else { QVERIFY(stored != media); }
      }
    }
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 15000);
    QVERIFY(closed.last().at(1).toBool());
    QTRY_VERIFY(dialog.isNull());
  }

  void desktopControls() {
    QFETCH(bool, lan);
    QFETCH(int, profile);
    const bool convert = profile > 0;
    const bool alternate = profile == -1;
    const bool profiled = profile == 480 || profile == 720 || profile == 1080;
    const bool mpeg2 = (profile == 720 || profile == 1080) && qEnvironmentVariableIsSet("BIGLYBTC_TEST_CONVERT_MPEG2");
    const bool sony = mpeg2 && qEnvironmentVariableIsSet("BIGLYBTC_TEST_RENDERER_SONY_BLURAY");
    const bool bravia = mpeg2 && qEnvironmentVariableIsSet("BIGLYBTC_TEST_RENDERER_SONY_BRAVIA");
    const auto console = qgetenv("BIGLYBTC_TEST_RENDERER_CONSOLE");
    const bool missingRequiredAudio = profiled && qEnvironmentVariableIsSet("BIGLYBTC_TEST_MISSING_ORIGINAL_AUDIO");
    const bool cancelAnalysis = profiled && qEnvironmentVariableIsSet("BIGLYBTC_TEST_CANCEL_RENDERER_ANALYSIS");
    auto renderer = lan ? std::make_unique<OwnedRenderer>(convert, alternate, mpeg2) : nullptr;
    if (renderer) { renderer->bravia = bravia; }
    const auto sourcePath = qEnvironmentVariable("BIGLYBTC_TEST_CONVERT_INPUT");
    const auto input = convert ? test::read(sourcePath) :
        alternate ? QByteArray(test::OwnedEngineFixture::PayloadBytes, 'm') : QByteArray{};
    QVERIFY(!convert || !input.isEmpty());
    const auto filename = convert ? QStringLiteral("sample.") + QFileInfo(sourcePath).suffix() : QStringLiteral("sample.mkv");
    const auto withheld = cancelAnalysis ? std::optional{0} : std::nullopt;
    test::OwnedEngineFixture fixture(false, false, input, 0, withheld.has_value(), withheld, {}, filename);
    for (const auto& file : fixture.files) {
      auto bytes = file.expected;
      if (withheld) { bytes[*withheld * 16384] ^= 1; }
      test::write(fixture.payload + '/' + file.relative, bytes);
    }
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    ui::LibraryWindow window;
    app::SessionBridge bridge;
    const auto selection = lan ? std::optional{app::LocalMediaInterface{QStringLiteral("lo"), QStringLiteral("127.0.0.1")}}
                               : std::nullopt;
    const auto ffmpeg = convert ? std::optional{app::LocalMediaFfmpeg{qEnvironmentVariable("BIGLYBTC_TEST_CONVERT_FFMPEG"),
        QByteArray::fromHex(qgetenv("BIGLYBTC_TEST_CONVERT_SHA256"))}} : std::nullopt;
    const auto mediaInfoPath = qEnvironmentVariable("BIGLYBTC_TEST_CONVERT_MEDIA_INFO");
    const auto analyzer = profiled && !mediaInfoPath.isEmpty() ? std::optional{app::LocalMediaProgram{mediaInfoPath,
        QByteArray::fromHex(qgetenv("BIGLYBTC_TEST_CONVERT_MEDIA_INFO_SHA256"))}} : std::nullopt;
    QVERIFY(!cancelAnalysis || analyzer);
    app::bindLocalMediaControls(window, bridge, selection, ffmpeg, analyzer);
    connect(&bridge, &app::SessionBridge::busyChanged, &window, &ui::LibraryWindow::setBusy);
    connect(&bridge, &app::SessionBridge::columnLayoutSessionReady, &window, &ui::LibraryWindow::beginColumnLayoutSession);
    connect(&bridge, &app::SessionBridge::snapshotReady, &window, &ui::LibraryWindow::setPresentation);
    connect(&bridge, &app::SessionBridge::detailsReady, &window, &ui::LibraryWindow::setDetails);
    connect(&window, &ui::LibraryWindow::detailsRequested, &bridge, &app::SessionBridge::details);
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy media(&bridge, &app::SessionBridge::localMediaReady);
    window.show();
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 10000);
    QVERIFY(bridge.downloadAction({current(rows)}, core::DownloadAction::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 15000);
    auto* action = window.findChild<QAction*>("classic-local-media");
    QVERIFY(action);
    action->trigger();
    QTRY_COMPARE_WITH_TIMEOUT(media.count(), 1, 10000);
    const auto port = static_cast<quint16>(media.last().at(1).toUInt());
    QVERIFY(port != 0);
    QCOMPARE(media.last().at(2).toUInt(), lan ? 1900u : 0u);
    QByteArray profileHint;
    if (bravia) { profileHint = "FriendlyName.dlna.org: LG DLNA DMP fixture"; }
    else if (sony) { profileHint = "X-AV-Client-Info: Sony Blu-ray"; }
    else if (console == "ps3") { profileHint = "X-AV-Client-Info: PLAYSTATION 3"; }
    else if (console == "xbox") { profileHint = "User-Agent: Xbox 360"; }
    if (!profileHint.isEmpty()) {
      QTcpSocket receiver;
      receiver.setProxy(QNetworkProxy::NoProxy);
      receiver.connectToHost(QHostAddress::LocalHost, port);
      QTRY_COMPARE(receiver.state(), QAbstractSocket::ConnectedState);
      const auto request = "GET /RootDevice.xml HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + profileHint + "\r\n\r\n";
      QCOMPARE(receiver.write(request), request.size());
      QByteArray response;
      QVERIFY(QTest::qWaitFor([&] {
        response += receiver.readAll();
        return receiver.state() == QAbstractSocket::UnconnectedState;
      }, 3000));
      QVERIFY(response.startsWith("HTTP/1.1 200 "));
    }
    QFile stored(fixture.profile + QStringLiteral("/biglybt.config"));
    QVERIFY(stored.open(QIODevice::ReadOnly));
    const auto settings = core::Document::parse(stored.readAll().toStdString());
    QVERIFY(settings && settings->find("Plugin.azupnpav.uuid"));

    auto* table = window.completeTable().model()->rowCount() ? &window.completeTable() : &window.incompleteTable();
    table->selectRow(0);
    QTRY_VERIFY(window.filesAction().isEnabled());
    window.filesAction().trigger();
    auto& files = window.filesTable();
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && files.model()->rowCount() == static_cast<int>(fixture.files.size()), 5000);
    const auto fetch = [&] {
      QTcpSocket client;
      client.setProxy(QNetworkProxy::NoProxy);
      client.connectToHost(QHostAddress::LocalHost, port);
      test::require(QTest::qWaitFor([&] { return client.state() == QAbstractSocket::ConnectedState; }, 2000),
          "Connect the fixture to the actual renderer resource");
      const auto request = "GET " + renderer->mediaUrl.path().toLatin1() + " HTTP/1.1\r\nHost: 127.0.0.1:" +
          QByteArray::number(port) + (convert ? "\r\n\r\n" : "\r\nRange: bytes=16381-16391\r\n\r\n");
      test::require(client.write(request) == request.size(), "Fetch the published renderer resource");
      QByteArray response;
      const auto finished = QTest::qWaitFor([&] {
        response += client.readAll();
        return client.state() == QAbstractSocket::UnconnectedState;
      }, profile == 2 ? 45000 : 4000);
      if (!finished) { qWarning("Renderer fixture received %lld bytes before its deadline", static_cast<long long>(response.size())); }
      test::require(finished, "Read the verified renderer response");
      return response;
    };
    if (renderer) {
      QSignalSpy catalogues(&bridge, &app::SessionBridge::mediaRenderersReady);
      QSignalSpy playback(&bridge, &app::SessionBridge::mediaPlaybackReady);
      auto* search = window.findChild<QAction*>("classic-find-media-renderers");
      QVERIFY(search);
      search->trigger();
      QTRY_COMPARE_WITH_TIMEOUT(catalogues.count(), 2, 6000);
      const auto names = qvariant_cast<ui::MediaRenderers>(catalogues.last().at(2));
      QCOMPARE(names.value(renderer->id), bravia ? QStringLiteral("BRAVIA Fixture") : QStringLiteral("Fixture Renderer"));
      QVERIFY(!bridge.busy());

      files.selectRow(0);
      const auto point = files.visualRect(files.model()->index(0, 0)).center();
      QVERIFY(files.viewport()->rect().contains(point));
      bool requested = false;
      const bool verifyLiveLabel = !convert && !alternate;
      bool labelChanged = false;
      QTimer::singleShot(0, &window, [&] {
        if (auto* popup = window.findChild<QMenu*>("files-priority-context")) {
          auto name = convert ? "files-converted-media-renderers" : "files-media-renderers";
          if (profile == 2) { name = "files-stream-media-renderers"; }
          if (profile == 480) { name = "files-480p-media-renderers"; }
          if (profile == 720) { name = mpeg2 ? "files-mpeg2-720p-media-renderers" : "files-720p-media-renderers"; }
          if (profile == 1080) { name = mpeg2 ? "files-mpeg2-1080p-media-renderers" : "files-1080p-media-renderers"; }
          if (auto* menu = popup->findChild<QMenu*>(QString::fromLatin1(name)); menu && menu->actions().size() == 1) {
            requested = true;
            auto* device = menu->actions().front();
            if (verifyLiveLabel) {
              auto renamed = names;
              renamed.insert(renderer->id, QStringLiteral("Fixture & Renderer (FIXTURE-PLAYER)"));
              window.setMediaRenderers(catalogues.last().at(0).toULongLong(), false, std::move(renamed));
              labelChanged = device->text() == QStringLiteral("Fixture && Renderer (FIXTURE-PLAYER)") && device->isEnabled();
            }
            device->trigger();
          }
          popup->close();
        }
      });
      emit files.customContextMenuRequested(point);
      QVERIFY(requested);
      QVERIFY(!verifyLiveLabel || labelChanged);
      if (cancelAnalysis) {
        QTRY_VERIFY_WITH_TIMEOUT(!playback.isEmpty() &&
            qvariant_cast<ui::MediaPlaybackState>(playback.last().at(1)) == ui::MediaPlaybackState::Preparing, 5000);
        auto* stopPlayback = window.findChild<QAction*>("classic-stop-media-playback");
        QVERIFY(stopPlayback);
        QTRY_VERIFY(stopPlayback->isEnabled());
        stopPlayback->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(qvariant_cast<ui::MediaPlaybackState>(playback.last().at(1)) ==
            ui::MediaPlaybackState::Stopped, 5000);
        fixture.releaseDelayedPiece();
        QTest::qWait(600);
        QVERIFY(renderer->calls.empty());
        QVERIFY(renderer->mediaUrl.isEmpty());
      } else if (missingRequiredAudio) {
        QTRY_VERIFY_WITH_TIMEOUT(!playback.isEmpty() &&
            qvariant_cast<ui::MediaPlaybackState>(playback.last().at(1)) == ui::MediaPlaybackState::Failed, 10000);
        QVERIFY(renderer->calls.empty());
        QVERIFY(renderer->mediaUrl.isEmpty());
      } else {
        const auto playbackTimeout = convert ? 30000 : 10000;
        QTRY_VERIFY_WITH_TIMEOUT(!playback.isEmpty() && qvariant_cast<ui::MediaPlaybackState>(playback.last().at(1)) ==
            ui::MediaPlaybackState::Playing, playbackTimeout);
        if (convert) {
          QVERIFY(std::ranges::any_of(playback, [](const auto& event) {
            return qvariant_cast<ui::MediaPlaybackState>(event.at(1)) == ui::MediaPlaybackState::Preparing;
          }));
          QVERIFY(renderer->mediaUrl.path().startsWith(u"/Content/transcoded-"));
          QVERIFY(renderer->mediaUrl.path().endsWith(mpeg2 ? u".vob" : u".mp4"));
        }
        QVERIFY(renderer->mediaUrl.isValid());
        QVERIFY(renderer->calls == std::vector<QByteArray>({"GetProtocolInfo", "PrepareForConnection", "SetAVTransportURI", "Play"}));
        const auto response = fetch();
        if (convert) {
          const auto header = response.indexOf("\r\n\r\n");
          const auto mime = mpeg2 ? "Content-Type: video/mpeg\r\n" : "Content-Type: video/mp4\r\n";
          QVERIFY(response.startsWith("HTTP/1.1 200 ") && response.contains(mime) && header > 0);
          auto encoded = response.sliced(header + 4);
          if (profile == 2) {
            QVERIFY(response.first(header).contains("Transfer-Encoding: chunked"));
            QByteArray decoded;
            bool complete = false;
            while (!encoded.isEmpty()) {
              const auto crlf = encoded.indexOf("\r\n");
              bool valid = false;
              const auto size = encoded.first(std::max<qsizetype>(0, crlf)).toLongLong(&valid, 16);
              QVERIFY(valid && size >= 0 && size <= encoded.size() - crlf - 4);
              if (size == 0) {
                QCOMPARE(encoded, QByteArray("0\r\n\r\n"));
                complete = true;
                break;
              }
              QCOMPARE(encoded.mid(crlf + 2 + size, 2), QByteArray("\r\n"));
              decoded += encoded.mid(crlf + 2, size);
              encoded.remove(0, crlf + 4 + size);
            }
            QVERIFY(complete && !decoded.isEmpty());
            encoded = std::move(decoded);
          }
          QVERIFY(encoded.size() > 1000 && encoded != input);
          if (mpeg2) { QVERIFY(encoded.startsWith(QByteArray::fromHex("000001ba"))); }
          else { QVERIFY(encoded.mid(4, 4) == "ftyp"); }
          if (profile == 2) { QVERIFY(encoded.contains("moof") && encoded.contains("mdat")); }
          if ((console == "ps3" || console == "xbox") && !mpeg2 && profiled) {
            QTemporaryDir reportDir;
            QVERIFY(reportDir.isValid() && analyzer);
            const auto path = reportDir.filePath(QStringLiteral("renderer.mp4"));
            test::write(path, encoded);
            QProcess probe;
            probe.start(analyzer->executable, {QStringLiteral("--Output=JSON"), path});
            const bool finished = probe.waitForFinished(5000);
            if (!finished) { probe.kill(); probe.waitForFinished(2000); }
            QVERIFY(finished && probe.exitStatus() == QProcess::NormalExit && probe.exitCode() == 0);
            const auto report = QJsonDocument::fromJson(probe.readAllStandardOutput()).object();
            const auto tracks = report.value("media").toObject().value("track").toArray();
            QJsonObject video;
            for (const auto& track : tracks) {
              const auto fields = track.toObject();
              if (fields.value("@type") == QJsonValue("Video")) { video = fields; break; }
            }
            if (profile == 480) {
              QCOMPARE(video.value("Format").toString(),QStringLiteral("MPEG-4 Visual"));
              QCOMPARE(video.value("Format_Profile").toString(),QStringLiteral("Simple"));
              QCOMPARE(video.value("Format_Level").toString(),
                  console == "ps3" ? QStringLiteral("4a") : QStringLiteral("5"));
              const auto width = video.value("Width").toString().toInt();
              const auto height = video.value("Height").toString().toInt();
              const auto rate = video.value("FrameRate").toString().toDouble();
              QVERIFY(width > 0 && width <= 640 && height > 0 && height <= 480 && rate > 0 && rate <= 30.0);
            } else {
              QCOMPARE(video.value("Format_Profile").toString(),
                  profile == 1080 ? QStringLiteral("High") : QStringLiteral("Constrained Baseline"));
            }
            if (profile == 1080) {
              const auto rate = video.value("FrameRate").toString().toDouble();
              const auto level = video.value("Format_Level").toString().toDouble();
              QVERIFY(rate > 0 && rate <= 30.0 && level > 0 && level <= 4.1);
            }
          }
          if (sony || bravia) {
            const auto control = qEnvironmentVariable("BIGLYBTC_TEST_RENDERER_GENERIC_VOB");
            QTemporaryDir analysis;
            QVERIFY(analysis.isValid() && QFileInfo(control).isAbsolute() && QFileInfo(control).isFile() && ffmpeg);
            const auto sonyOutput = analysis.filePath(QStringLiteral("sony.vob"));
            test::write(sonyOutput, encoded);
            const auto level = [&](const QString& file) -> std::optional<double> {
              QProcess decoder;
              decoder.start(ffmpeg->executable, {"-hide_banner", "-nostdin", "-protocol_whitelist", "file", "-f", "mpeg", "-i", file,
                  "-map", "0:a:0", "-af", "volumedetect", "-f", "null", "-"});
              if (!decoder.waitForFinished(5000)) {
                decoder.kill();
                decoder.waitForFinished(2000);
                return std::nullopt;
              }
              if (decoder.exitStatus() != QProcess::NormalExit || decoder.exitCode() != 0) { return std::nullopt; }
              static const QRegularExpression volume(QStringLiteral(R"(mean_volume: (-?\d+(?:\.\d+)?) dB)"));
              const auto match = volume.match(QString::fromLatin1(decoder.readAllStandardError()));
              return match.hasMatch() ? std::optional{match.captured(1).toDouble()} : std::nullopt;
            };
            const auto reference = level(control);
            const auto received = level(sonyOutput);
            QVERIFY(reference && received);
            const double expected = profile == 720 ? 6.0 : 0.0;
            QVERIFY(*received - *reference >= expected - 0.5 && *received - *reference <= expected + 0.5);
          }
          const auto output = qEnvironmentVariable("BIGLYBTC_TEST_CONVERT_OUTPUT");
          if (!output.isEmpty()) { test::write(output, encoded); }
        } else {
          QVERIFY(response.startsWith("HTTP/1.1 206 ") && response.endsWith(fixture.files.front().expected.mid(16381, 11)));
          if (alternate) { QVERIFY(response.contains("Content-Type: video/x-mkv\r\n")); }
        }
        auto* stopPlayback = window.findChild<QAction*>("classic-stop-media-playback");
        QVERIFY(stopPlayback);
        stopPlayback->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(qvariant_cast<ui::MediaPlaybackState>(playback.last().at(1)) ==
            ui::MediaPlaybackState::Stopped, 5000);
        QCOMPARE(renderer->calls.back(), QByteArray("ConnectionComplete"));
        QVERIFY(fetch().startsWith("HTTP/1.1 404 "));
      }
    }

    QSignalSpy publications(&window, &ui::LibraryWindow::localMediaFileRequested);
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QElapsedTimer readiness;
    readiness.start();
    // Startup can expose the saved row before the managed recheck has finished.
    while (media.count() < 2 && readiness.elapsed() < 8000) {
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && files.model()->rowCount() == static_cast<int>(fixture.files.size()), 3000);
      files.selectRow(0);
      const auto point = files.visualRect(files.model()->index(0, 0)).center();
      QVERIFY(files.viewport()->rect().contains(point));
      QTimer::singleShot(0, &window, [&] {
        if (auto* popup = window.findChild<QMenu*>("files-priority-context")) {
          if (auto* publish = popup->findChild<QAction*>("files-copy-local-media")) { publish->trigger(); }
          popup->close();
        }
      });
      emit files.customContextMenuRequested(point);
      QTest::qWait(250);
    }
    QVERIFY(!publications.isEmpty());
    QVERIFY2(media.count() == 2, messages.isEmpty() ? "No publication result" :
        messages.last().at(0).toString().toUtf8().constData());
    const auto url = media.last().at(3).toByteArray();
    QVERIFY(url.startsWith("http://127.0.0.1:" + QByteArray::number(port) + "/Content/"));
    QCOMPARE(QApplication::clipboard()->text(), QString::fromLatin1(url));
    if (alternate) {
      const auto republished = fetch();
      QVERIFY(republished.startsWith("HTTP/1.1 206 ") && republished.contains("Content-Type: video/x-matroska\r\n"));
      qInfo("PASS desktop renderer negotiates the original HTTP MIME alternative and retires it on Stop");
    }

    action->trigger();
    QTRY_COMPARE_WITH_TIMEOUT(media.count(), 3, 10000);
    QCOMPARE(media.last().at(1).toUInt(), 0u);
    QVERIFY(bridge.closeSession());
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 15000);
  }
};

QTEST_MAIN(MediaHostTests)
#include "media_host_tests.moc"
