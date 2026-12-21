// SPDX-License-Identifier: GPL-2.0-or-later
#include "owned_engine_fixture.hpp"
#ifdef BIGLYBTC_PEX_OBSERVATION_SDK
#include "pex_reporter_fixture.hpp"
#endif
#include "versioned_verified_seeding_fixture.hpp"
#include "existing_controls_fixture.hpp"
#include "library_window.hpp"
#include "local_rpc_controls.hpp"
#include "local_rpc_service.hpp"
#include "original_file_io.hpp"
#include "encoded_document.hpp"
#include "library_view.hpp"
#include "profile.hpp"
#include "persistent_runtime_guard.hpp"
#include "rpc_profile.hpp"
#include "rpc_identity_store.hpp"
#include "library_commands.hpp"
#include "session_bridge.hpp"
#include "lan_tracker_message.hpp"

#include <algorithm>
#include <limits>
#include <QAction>
#include <QCryptographicHash>
#include <QFile>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QScopeGuard>
#include <QTcpServer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkProxy>
#include <QNetworkDatagram>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTcpSocket>
#include <QUrl>
#include <QtEndian>
#include <QtTest>
#include <libtorrent/entry.hpp>
#ifdef BIGLYBTC_RPC_PAYLOAD_CLOCK_SDK
#include <libtorrent/aux_/biglybtc_payload_activity.hpp>
#endif
#include <zlib.h>

namespace {
using namespace biglybtc;

constexpr int HttpSeedTrackerId = 256;
constexpr int AzureusDhtTrackerId = 257;
constexpr int MainlineDhtTrackerId = 258;
constexpr int IncomingTrackerId = 259;
constexpr int PexTrackerId = 260;
constexpr int PeerCacheTrackerId = 261;
constexpr int LanTrackerId = 262;

void saveId(test::OwnedEngineFixture& fixture, std::int64_t id) {
  const auto bytes = test::read(fixture.stateFile).toStdString();
  auto state = core::Document::parse(bytes);
  test::require(bool(state), "Parse the generated original state");
  const auto* source = state->find("attributes");
  auto attributes = core::Document::parse(source ? bytes.substr(source->begin, source->end - source->begin) : "de");
  test::require(attributes && attributes->replaceValue("Plugin.xmwebui.xmui.dl.id", "i" + std::to_string(id) + "e") &&
      attributes->replaceValue("parameters", "d25:stats.download.added.timei1700000432999ee") &&
      state->replaceValue("attributes", attributes->serialize()) &&
      state->replaceValue("comment", "17:Generated comment") &&
      state->replaceValue("created by", "11:RPC fixture") &&
      state->replaceValue("creation date", "i1700000106e"), "Install a generated original ID and metainfo");
  test::write(fixture.stateFile, QByteArray::fromStdString(state->serialize()));
}

void saveCachedIdentity(const test::OwnedEngineFixture& fixture, const QString& path, bool duplicate) {
  const auto raw = test::read(fixture.stateFile).toStdString();
  const auto primary = core::Document::parse(raw);
  const auto* source = primary ? primary->find("attributes") : nullptr;
  test::require(source, "Read original cached identity attributes from the generated torrent");
  auto attributes = core::Document::parse(raw.substr(source->begin, source->end - source->begin));
  auto selected = core::Document::parse("de");
  test::require(attributes && attributes->replaceValue("Plugin.xmwebui.xmui.dl.id", "i0e") &&
      attributes->replaceValue("parameters", "d25:stats.download.added.timei1700000654888ee") &&
      attributes->replaceValue("opaque.cache", "11:retain-this"), "Generate the authoritative saved cache attributes");
  const auto hash = fixture.hash->bytes();
  test::require(selected && selected->replaceValue("hash", "20:" + std::string(
          reinterpret_cast<const char*>(hash.data()), hash.size())) &&
      selected->replaceValue("name", "16:Cached test name") &&
      selected->replaceValue("attributes", attributes->serialize()), "Generate the selected original cache entry");
  const auto neighbor = "d4:hash20:" + std::string(20, 'n') + "4:name8:neighbor6:opaque3:raw" + "e";
  const auto entry = selected->serialize();
  const auto cache = "d6:opaque8:preserve5:statel" + entry + (duplicate ? entry : "") + neighbor + "ee";
  const auto file = ::gzopen(path.toUtf8().constData(), "wb");
  test::require(file, "Open the generated original gzip cache");
  const auto written = ::gzwrite(file, cache.data(), static_cast<unsigned int>(cache.size()));
  const auto closed = ::gzclose(file);
  test::require(written == static_cast<int>(cache.size()) && closed == Z_OK, "Save the generated original gzip cache");
}

void saveTorrentTransferPrefix(const test::OwnedEngineFixture& fixture, bool disabledLimit) {
  const auto path = fixture.profile + QStringLiteral("/downloads.config");
  const auto source = test::read(path).toStdString();
  auto inventory = core::Document::parse(source);
  const auto* list = inventory ? inventory->find("downloads") : nullptr;
  test::require(list && list->children.size() == 1, "Read the selected generated original inventory");
  const auto& selected = list->children.front();
  auto download = core::Document::parse(source.substr(selected.begin, selected.end - selected.begin));
  test::require(download && download->replaceValue("downloaded", "i321e") &&
      download->replaceValue("uploaded", "i654e") &&
      download->replaceValue("maxdl", disabledLimit ? "i4294967295e" : "i65536e") &&
      download->replaceValue("maxul", "i777e") &&
      inventory->replaceValue("downloads", "l" + download->serialize() + "e"),
      "Write exact generated original transfer totals");
  test::write(path, QByteArray::fromStdString(inventory->serialize()));
}

void addRemoteProfileFields(const test::OwnedEngineFixture& fixture, core::Document& settings, bool encrypted) {
  const auto path = fixture.payload.toUtf8();
  test::require(settings.replaceValue("Default save path", std::to_string(path.size()) + ':' + path.toStdString()) &&
      settings.replaceValue("TCP.Listen.Port", "i42106e") &&
      settings.replaceValue("Listen.Port.Randomize.Enable", "i1e") &&
      settings.replaceValue("network.transport.encrypted.require", encrypted ? "i1e" : "i0e") &&
      settings.replaceValue("max downloads", "i7e") && settings.replaceValue("max active torrents", "i9e") &&
      settings.replaceValue("Max Download Speed KBs", encrypted ? "i0e" : "i900e") &&
      settings.replaceValue("config.ui.speed.partitions.manual.download.last", "i600e") &&
      settings.replaceValue("Rename Incomplete Files", encrypted ? "i1e" : "i0e") &&
      settings.replaceValue("download.history.active.size", "i4e") &&
      settings.replaceValue("download.history.dead.size", "i3e") &&
      settings.replaceValue("locale.set.complete.count", "i9e") &&
      settings.replaceValue("Max.Peer.Connections.Total", "i400e"),
      "Write selected original core preferences into a generated profile");
}

void saveArchive(test::OwnedEngineFixture& fixture, std::int64_t unnamedId = 41, std::int64_t archivedLength = 64) {
  auto archive = core::Document::parse("de");
  auto stub = core::Document::parse("de");
  auto unnamed = core::Document::parse("de");
  const auto archived = (fixture.payload + QStringLiteral("/archived.bin")).toStdString();
  test::require(archive && stub && unnamed &&
      stub->replaceValue("hash", "20:" + std::string(20, 'a')) &&
      stub->replaceValue("attr", "d25:Plugin.xmwebui.xmui.dl.idi25ee") &&
      stub->replaceValue("name", "18:Generated Archived") &&
      stub->replaceValue("dt", "i1700000123456e") &&
      stub->replaceValue("l", std::to_string(archived.size()) + ':' + archived) &&
      stub->replaceValue("s", "i32768e") &&
      stub->replaceValue("files", "ld3:leni" + std::to_string(archivedLength) + "e3:rel10:sample.binee") &&
      unnamed->replaceValue("hash", "20:" + std::string(20, 'b')) &&
      unnamed->replaceValue("attr", "d25:Plugin.xmwebui.xmui.dl.idi" + std::to_string(unnamedId) + "ee") &&
      archive->replaceValue("stubs", "l" + stub->serialize() + unnamed->serialize() + "e"),
      "Write generated original archive stubs");
  test::write(fixture.profile + QStringLiteral("/dlarchive.config"), QByteArray::fromStdString(archive->serialize()));
}

int reserveRpcPort() {
  QTcpServer reservation;
  reservation.setProxy(QNetworkProxy::NoProxy);
  test::require(reservation.listen(QHostAddress::LocalHost, 0), "Reserve a generated original RPC port");
  const int port = reservation.serverPort();
  reservation.close();
  return port;
}

void setListenerFields(core::Document& settings, int port, bool viewOnly) {
  const auto digest = QCryptographicHash::hash(QByteArrayView("generated-token"), QCryptographicHash::Sha1);
  const std::string prefix = viewOnly ? "Plugin.generated-xmwebui." : "Plugin.xmwebui.";
  test::require(settings.replaceValue("PluginInfo.xmwebui.enabled", "i1e") &&
      settings.replaceValue(prefix + "Enable", "i1e") &&
      settings.replaceValue(prefix + "Password Enable", "i1e") &&
      settings.replaceValue(prefix + "Port", "i" + std::to_string(port) + "e") &&
      settings.replaceValue(prefix + "Protocol", "4:hTtP") &&
      settings.replaceValue(prefix + "Mode", viewOnly ? "4:vIeW" : "4:FuLl") &&
      settings.replaceValue("opaque.rpc.fixture", "8:retained") &&
      settings.replaceValue(prefix + "User", "14:generated-user") &&
      settings.replaceValue(prefix + "Password", "20:" + digest.toStdString()),
      "Write generated original WebPlugin credentials");
  if (viewOnly) {
    test::require(bool(settings.replaceValue(prefix + "xmwebui.hidearchived", "i1e")),
        "Hide archived downloads using the installed original directory");
  }
}

int saveListener(test::OwnedEngineFixture& fixture, bool viewOnly) {
  const auto port = reserveRpcPort();
  auto settings = core::Document::parse("de");
  test::require(bool(settings), "Create an original listener configuration");
  setListenerFields(*settings, port, viewOnly);
  addRemoteProfileFields(fixture, *settings, true);
  test::write(fixture.profile + QStringLiteral("/biglybt.config"), QByteArray::fromStdString(settings->serialize()));
  return port;
}

QByteArray exchange(quint16 port, const QByteArray& request) {
  QTcpSocket socket;
  socket.setProxy(QNetworkProxy::NoProxy);
  socket.connectToHost(QHostAddress::LocalHost, port);
  test::require(QTest::qWaitFor([&] { return socket.state() == QAbstractSocket::ConnectedState; }, 4000),
      "Connect to the actual RPC listener");
  test::require(socket.write(request) == request.size(), "Send the generated local RPC request");
  QByteArray data;
  test::require(QTest::qWaitFor([&] {
    data += socket.readAll();
    return socket.state() == QAbstractSocket::UnconnectedState;
  }, 5000), "Collect the owned RPC response");
  return data;
}

QByteArray sessionId(const QByteArray& response) {
  constexpr QByteArrayView header("\r\nx-transmission-session-id: ");
  const auto at = response.toLower().indexOf(header);
  if (at < 0) { return {}; }
  const auto start = at + header.size();
  return response.mid(start, response.indexOf("\r\n", start) - start);
}
} // namespace

class LocalRpcHostTests final : public QObject {
  Q_OBJECT
  enum TrackerReply { MalformedPeers, Refusal, EmbeddedNull, LongReason, OversizedReason, OversizedBody };
private slots:
  void commitsRpcStateOnlyWhenAReplyIsQueued() {
    plugins::rpc::LocalRpcHttpServer listener;
    QTcpSocket dropped;
    dropped.setProxy(QNetworkProxy::NoProxy);
    int dispatched = 0;
    int committed = 0;
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && listener.start(0, std::move(*credentials), [&](const auto& call) -> plugins::rpc::DispatchResult {
      if (!call.replyCommit) {
        return std::unexpected(plugins::rpc::Failure{plugins::rpc::Failure::Kind::Textual, QStringLiteral("Missing commit"), {}});
      }
      *call.replyCommit = [&] { ++committed; };
      if (++dispatched == 1) {
        dropped.abort();
        QTest::qWait(50);
      }
      return QJsonObject{};
    }));
    const auto port = listener.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const QByteArray body = R"({"method":"torrent-get"})";
    const auto request = "POST /rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) + "\r\n" + basic +
        "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
    dropped.connectToHost(QHostAddress::LocalHost, port);
    QTRY_COMPARE(dropped.state(), QAbstractSocket::ConnectedState);
    QCOMPARE(dropped.write(request), request.size());
    QTRY_COMPARE(dispatched, 1);
    QCOMPARE(committed, 0);
    QVERIFY(exchange(port, request).startsWith("HTTP/1.1 200 "));
    QCOMPARE(dispatched, 2);
    QCOMPARE(committed, 1);
  }

  void abortedBackpressuredReplyDoesNotCommitRpcState() {
    plugins::rpc::LocalRpcHttpServer listener;
    QTcpSocket dropped;
    dropped.setProxy(QNetworkProxy::NoProxy);
    dropped.setReadBufferSize(1024);
    QPointer<QTcpSocket> serverSocket;
    int dispatched = 0;
    int committed = 0;
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && listener.start(0, std::move(*credentials), [&](const auto& call) -> plugins::rpc::DispatchResult {
      if (!call.replyCommit) {
        return std::unexpected(plugins::rpc::Failure{plugins::rpc::Failure::Kind::Textual, QStringLiteral("Missing commit"), {}});
      }
      *call.replyCommit = [&] { ++committed; };
      if (++dispatched == 1) {
        serverSocket = listener.findChild<QTcpSocket*>();
        if (serverSocket) { serverSocket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, 4096); }
        return QJsonObject{{QStringLiteral("owned-padding"), QString(900 * 1024, 'x')}};
      }
      return QJsonObject{};
    }));
    const auto port = listener.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const QByteArray body = R"({"method":"torrent-get"})";
    const auto request = "POST /rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) + "\r\n" + basic +
        "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
    dropped.connectToHost(QHostAddress::LocalHost, port);
    QTRY_COMPARE(dropped.state(), QAbstractSocket::ConnectedState);
    dropped.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 4096);
    QCOMPARE(dropped.write(request), request.size());
    QTRY_VERIFY_WITH_TIMEOUT(serverSocket && serverSocket->bytesToWrite() > 0, 1000);
    QCOMPARE(committed, 0);
    dropped.abort();
    QTRY_VERIFY(serverSocket.isNull());
    QCOMPARE(committed, 0);
    QVERIFY(exchange(port, request).startsWith("HTTP/1.1 200 "));
    QCOMPARE(dispatched, 2);
    QCOMPARE(committed, 1);
  }

  void replyCommitMayCloseItsListener() {
    plugins::rpc::LocalRpcHttpServer listener;
    bool committed = false;
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && listener.start(0, std::move(*credentials), [&](const auto& call) -> plugins::rpc::DispatchResult {
      if (!call.replyCommit) {
        return std::unexpected(plugins::rpc::Failure{plugins::rpc::Failure::Kind::Textual, QStringLiteral("Missing commit"), {}});
      }
      *call.replyCommit = [&] {
        committed = true;
        listener.stop();
      };
      return QJsonObject{};
    }));
    const auto port = listener.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const QByteArray body = R"({"method":"torrent-get"})";
    const auto request = "POST /rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) + "\r\n" + basic +
        "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
    QVERIFY(exchange(port, request).startsWith("HTTP/1.1 200 "));
    QVERIFY(committed);
    QCOMPARE(listener.port(), quint16{0});
  }

  void oversizedRecentPollKeepsPendingRowsAndRemovals() {
    test::OwnedEngineFixture fixture(false);
    static_cast<void>(saveListener(fixture, false));
    const auto encoded = existing_controls_fixture::b;
    std::string stubs = "d5:stubsl";
    const auto name = encoded(std::string(32768, 'x'));
    for (int id = 1; id <= 33; ++id) {
      auto hash = std::string(20, 'r');
      hash.back() = static_cast<char>(id);
      stubs += "d4:attrd25:Plugin.xmwebui.xmui.dl.idi" + std::to_string(id) + "ee4:hash" + encoded(hash) +
          "4:name" + name + 'e';
    }
    stubs += "ee";
    test::write(fixture.profile + QStringLiteral("/dlarchive.config"), QByteArray::fromStdString(stubs));
    auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease);
    auto presentation = std::make_shared<ui::LibraryPresentation>();
    presentation->revision = 1;
    app::LocalRpcService rpc(*lease, "xmwebui", [&] { return presentation; }, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {});
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && rpc.start(0, std::move(*credentials)));
    rpc.noteRemovedTorrent(1001);
    const auto port = rpc.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto read = [&](const QByteArray& json) {
      const auto wire = request(json, session);
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto names = R"({"method":"torrent-get","arguments":{"ids":"recently-active","fields":["name"]}})";
    QCOMPARE(read(names).value("result"), QJsonValue("The changed rows exceed the RPC reply bound."));
    QCOMPARE(read(names).value("result"), QJsonValue("The changed rows exceed the RPC reply bound."));
    const auto ids = R"({"method":"torrent-get","arguments":{"ids":"recently-active","fields":["id"]}})";
    const auto delivered = read(ids).value("arguments").toObject();
    QCOMPARE(delivered.value("torrents").toArray().size(), 33);
    QCOMPARE(delivered.value("removed").toArray(), QJsonArray{1001});
    const auto repeated = read(ids).value("arguments").toObject();
    QVERIFY(repeated.value("torrents").toArray().isEmpty());
    QVERIFY(!repeated.contains("removed"));
  }

  void servesPinnedWebAssetsWithLocalAuthentication() {
    plugins::rpc::LocalRpcHttpServer listener;
    int dispatched = 0;
    QString method;
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && listener.start(0, std::move(*credentials), [&](const auto& call) -> plugins::rpc::DispatchResult {
      ++dispatched;
      method = call.method;
      return QJsonObject{};
    }));
    const auto port = listener.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](QByteArray verb, const QByteArray& path, bool authenticated = true,
                             const QByteArray& hostname = "127.0.0.1") {
      return exchange(port, std::move(verb) + ' ' + path + " HTTP/1.1\r\nHost: " + hostname + ':' +
          QByteArray::number(port) + "\r\n" + (authenticated ? basic : QByteArray{}) + "\r\n");
    };
    const auto digest = [](const QByteArray& response) {
      return QCryptographicHash::hash(response.mid(response.indexOf("\r\n\r\n") + 4), QCryptographicHash::Sha256).toHex();
    };
    QVERIFY(request("GET", "/transmission/web/", false).startsWith("HTTP/1.1 401 "));
    QVERIFY(request("GET", "/transmission/web/", true, "owned.invalid").startsWith("HTTP/1.1 400 "));
    const auto redirect = request("GET", "/");
    QVERIFY(redirect.startsWith("HTTP/1.1 302 ") && redirect.contains("Location: /transmission/web/\r\n"));
    const auto index = request("GET", "/transmission/web/");
    QVERIFY(index.startsWith("HTTP/1.1 200 ") && index.contains("Content-Type: text/html; charset=UTF-8\r\n"));
    QCOMPARE(digest(index), QByteArray("dd4b6471cc0c0c6c93c6807859854b9953ba5f0f6bb2976f67b2dbd8f09d466c"));
    const auto script = request("GET", "/transmission/web/javascript/common.js?v=owned");
    QVERIFY(script.startsWith("HTTP/1.1 200 ") && script.contains("Content-Type: text/javascript; charset=UTF-8\r\n"));
    QCOMPARE(digest(script), QByteArray("906dac76ae2237da567c80cf244f2c3343eb89216db76c907bfffcad0ffebe1a"));
    std::array<QTcpSocket, 12> concurrent;
    for (auto& socket : concurrent) { socket.connectToHost(QHostAddress::LocalHost, port); }
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::all_of(concurrent, [](const auto& socket) {
      return socket.state() == QAbstractSocket::ConnectedState;
    }), 1500);
    const auto asset = "GET /transmission/web/javascript/common.js HTTP/1.1\r\nHost: 127.0.0.1:" +
        QByteArray::number(port) + "\r\n" + basic + "\r\n";
    for (auto& socket : concurrent) { QCOMPARE(socket.write(asset), asset.size()); }
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::all_of(concurrent, [](const auto& socket) {
      return socket.state() == QAbstractSocket::UnconnectedState;
    }), 2500);
    for (auto& socket : concurrent) { QCOMPARE(digest(socket.readAll()), digest(script)); }
    const auto icon = request("GET", "/transmission/web/images/favicon.png");
    QVERIFY(icon.startsWith("HTTP/1.1 200 ") && icon.contains("Content-Type: image/png\r\n"));
    QCOMPARE(digest(icon), QByteArray("ac14c7c8fd539318b9630afbee737fbb5eae109afcd6b13e9756457dd69f2473"));
    const auto head = request("HEAD", "/transmission/web/images/favicon.png");
    const auto iconBodyLength = icon.size() - icon.indexOf("\r\n\r\n") - 4;
    QVERIFY(head.startsWith("HTTP/1.1 200 ") && head.endsWith("\r\n\r\n"));
    QVERIFY(head.contains("Content-Length: " + QByteArray::number(iconBodyLength) + "\r\n"));
    QCOMPARE(head.indexOf("\r\n\r\n") + 4, head.size());
    QVERIFY(request("POST", "/transmission/web/").startsWith("HTTP/1.1 405 "));
    QVERIFY(request("GET", "/transmission/web/../x.html").startsWith("HTTP/1.1 404 "));
    QVERIFY(request("GET", "/transmission/web/%2e%2e/x.html").startsWith("HTTP/1.1 404 "));
    QVERIFY(request("GET", "/transmission/web/missing.js").startsWith("HTTP/1.1 404 "));
    QVERIFY(request("GET", "/transmission/rpc").startsWith("HTTP/1.1 405 "));
    const auto provenance = request("GET", "/transmission/web/WEB_SOURCE_PROVENANCE.json");
    const auto manifest = QJsonDocument::fromJson(provenance.mid(provenance.indexOf("\r\n\r\n") + 4)).object();
    const auto files = manifest.value("files_sha256").toObject();
    const auto localFiles = manifest.value("local_files_sha256").toObject();
    QCOMPARE(files.size(), 89);
    const QStringList localScripts{QStringLiteral("javascript/inspector.js"), QStringLiteral("javascript/prefs-dialog.js"),
        QStringLiteral("javascript/remote.js"),
        QStringLiteral("javascript/torrent-row.js"), QStringLiteral("javascript/torrent.js"), QStringLiteral("javascript/transmission.js")};
    QCOMPARE(localFiles.keys(), localScripts);
    QCOMPARE(manifest.value("commit"), QJsonValue("c9ab8f7cd62b2874f7385772992c0288a224e85d"));
    for (auto file = files.constBegin(); file != files.constEnd(); ++file) {
      const auto response = request("GET", "/transmission/web/" + file.key().toUtf8());
      QVERIFY2(response.startsWith("HTTP/1.1 200 "), qPrintable(file.key()));
      const auto expected = localFiles.contains(file.key()) ? localFiles.value(file.key()) : file.value();
      QVERIFY2(digest(response) == expected.toString().toLatin1(), qPrintable(file.key()));
    }
    const auto fallback = request("HEAD", "/transmission/web/javascript/easyxdm-2.4.18.4.swf");
    QVERIFY(fallback.contains("Content-Disposition: attachment\r\n"));
    QVERIFY(fallback.contains("Content-Type: application/octet-stream\r\n"));
    QCOMPARE(dispatched, 0);
    const auto host = "127.0.0.1:" + QByteArray::number(port);
    const auto page = QUrl::fromEncoded("http://" + host + "/transmission/web/");
    const auto rpcPath = page.resolved(QUrl(QStringLiteral("./transmission/rpc"))).path().toLatin1();
    const QByteArray body = R"({"method":"session-get"})";
    const auto post = [&](const QByteArray& path, const QByteArray& extra = {}) {
      return exchange(port, "POST " + path + " HTTP/1.1\r\nHost: " + host + "\r\n" + basic + extra +
          "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    };
    for (const auto& path : {rpcPath, QByteArray("/transmission/rpc"), QByteArray("/rpc")}) {
      QVERIFY(post(path, "Origin: http://owned.invalid\r\n").startsWith("HTTP/1.1 403 "));
      QVERIFY(post(path, "Origin: null\r\n").startsWith("HTTP/1.1 403 "));
      QVERIFY(post(path, "Sec-Fetch-Site: cross-site\r\n").startsWith("HTTP/1.1 403 "));
    }
    QCOMPARE(dispatched, 0);
    const auto origin = "Origin: http://" + host + "\r\nSec-Fetch-Site: same-origin\r\n";
    const auto challenge = post(rpcPath, origin);
    QVERIFY(challenge.startsWith("HTTP/1.1 409 "));
    const auto token = sessionId(challenge);
    QVERIFY(!token.isEmpty());
    QVERIFY(post(rpcPath, origin + "X-Transmission-Session-Id: " + token + "\r\n").startsWith("HTTP/1.1 200 "));
    QCOMPARE(dispatched, 1);
    QCOMPARE(method, QStringLiteral("session-get"));
  }

  void retainProviderActivityThroughPause() {
#ifndef BIGLYBTC_RPC_PAYLOAD_CLOCK_SDK
    QSKIP("The selected SDK does not preserve payload clocks across resets");
#else
    libtorrent::aux::biglybtc_payload_activity clock;
    clock.start(100000);
    clock.received(104100);
    clock.stop(105000, true);
    clock.received(106100);
    const auto draining = clock.read(106200);
    QVERIFY(!draining.settled);
    QCOMPARE(draining.stopped_ms, std::int64_t{0});
    clock.drained(107250);
    const auto paused = clock.read(150000);
    QVERIFY(paused.settled && paused.received_known && !paused.sent_known);
    QCOMPARE(paused.stopped_ms, std::int64_t{107250});
    QCOMPARE(paused.received_idle_seconds, 1);

    clock.start(150000);
    const auto restarted = clock.read(152000);
    QVERIFY(!restarted.settled);
    QCOMPARE(restarted.stopped_ms, paused.stopped_ms);
    QCOMPARE(restarted.received_idle_seconds, 3);
    clock.stop(153000, false);
    clock.start(153100);
    const auto resumed = clock.read(155100);
    QCOMPARE(resumed.received_idle_seconds, 6);
    QCOMPARE(resumed.elapsed_seconds, std::int64_t{12});
    QVERIFY(!resumed.sent_known);

    clock.sent(164100);
    QCOMPARE(clock.read(163999).sent_idle_seconds, 0);
    QCOMPARE(clock.read(164001).sent_idle_seconds, 1);
    clock.stop(165000, true);
    clock.sent(166100);
    const auto drainingAgain = clock.read(166200);
    QVERIFY(!drainingAgain.settled);
    QCOMPARE(drainingAgain.stopped_ms, std::int64_t{153000});
    clock.start(168100);
    const auto beforeRollback = clock.read(168100);
    QCOMPARE(beforeRollback.stopped_ms, std::int64_t{153000});
    QCOMPARE(beforeRollback.sent_idle_seconds, 2);
    const auto afterRollback = clock.read(160000);
    QCOMPARE(afterRollback.sent_idle_seconds, beforeRollback.sent_idle_seconds);
    QCOMPARE(afterRollback.elapsed_seconds, beforeRollback.elapsed_seconds);

    libtorrent::aux::biglybtc_payload_activity wrapped;
    wrapped.restore(-1, std::numeric_limits<std::int32_t>::max());
    wrapped.start(100000);
    wrapped.stop(101000, false);
    wrapped.start(150000);
    QCOMPARE(wrapped.read(155000).sent_idle_seconds, std::numeric_limits<std::int32_t>::min());
    QCOMPARE(wrapped.read(155000).received_idle_seconds, -1);
#endif
  }

  void reportWantedFileProgress_data() {
    QTest::addColumn<int>("sharedPieceBytes");
    QTest::newRow("aligned") << 0;
    QTest::newRow("wanted-and-skipped-share-piece") << 911;
  }

  void reportWantedFileProgress() {
    QFETCH(int, sharedPieceBytes);
    test::OwnedEngineFixture fixture(true, true, {}, sharedPieceBytes);
    saveId(fixture, 37);
    saveArchive(fixture, 41, -64);
    const auto selectedPath = fixture.payload + '/' + fixture.files[0].relative;
    const auto skippedPath = fixture.payload + '/' + fixture.files[1].relative;
    auto skippedBefore = test::read(skippedPath);
    if (sharedPieceBytes) {
      skippedBefore.replace(0, sharedPieceBytes, fixture.files[1].expected.first(sharedPieceBytes));
      test::write(skippedPath, skippedBefore);
    }
    const qint64 wanted = fixture.files[0].expected.size();
    auto metadata = core::Document::parse(test::read(fixture.stateFile).toStdString());
    QVERIFY(metadata && metadata->find("attributes"));
    auto attrs = core::Document::parse(core::encodeValue(*metadata->find("attributes")).value());
    auto parameters = core::Document::parse(attrs && attrs->find("parameters")
        ? core::encodeValue(*attrs->find("parameters")).value() : "de");
    QVERIFY(parameters && parameters->replaceValue("stats.download.last.active.time", "i1700000999876e"));
    QVERIFY(attrs && attrs->replaceValue("parameters", parameters->serialize()) &&
        attrs->replaceValue("skipfss", "i" + std::to_string(skippedBefore.size()) + "e") &&
        attrs->replaceValue("skipbdl", "i7e") &&
        attrs->replaceValue("filedownloaded", "d10:downloadedli0ei7eee") &&
        metadata->replaceValue("attributes", attrs->serialize()));
    test::write(fixture.stateFile, QByteArray::fromStdString(metadata->serialize()));
    const auto inventoryPath = fixture.profile + QStringLiteral("/downloads.config");
    auto inventory = core::Document::parse(test::read(inventoryPath).toStdString());
    QVERIFY(inventory && inventory->find("downloads") && inventory->find("downloads")->children.size() == 1);
    auto entry = core::Document::parse(core::encodeValue(inventory->find("downloads")->children.front()).value());
    QVERIFY(entry && entry->replaceValue("state", "i70e") &&
        entry->replaceValue("completedbytes", "i7e") &&
        entry->replaceValue("maxdl", "i16384e") &&
        entry->replaceValue("file_priorities", "li1ei0ee") &&
        inventory->replaceValue("downloads", "l" + entry->serialize() + "e"));
    test::write(inventoryPath, QByteArray::fromStdString(inventory->serialize()));

    const auto configuredPort = saveListener(fixture, false);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 10000);
#ifdef BIGLYBTC_BOUNDED_PEER_INFO_SDK
    QVERIFY(fixture.boundedPeerCount(0, 0) == 0);
#endif
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !snapshots.empty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const auto port = static_cast<quint16>(listening.last().at(1).toUInt());
    QCOMPARE(int(port), configuredPort);
    const auto credentials = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + credentials + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto id = sessionId(exchange(port, request({})));
    QVERIFY(!id.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + id + "\r\n";
    const auto send = [&](const QByteArray& json) {
      const auto response = exchange(port, request(json, session));
      return QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto reloadedScript = exchange(port, "GET /transmission/web/javascript/torrent.js HTTP/1.1\r\nHost: 127.0.0.1:" +
        QByteArray::number(port) + "\r\n" + credentials + "\r\n");
    QVERIFY(reloadedScript.startsWith("HTTP/1.1 200 "));
    const QString javascript = QString::fromUtf8(reloadedScript.mid(reloadedScript.indexOf("\r\n\r\n") + 4));
    const QRegularExpression fieldName(QStringLiteral("'([A-Za-z][A-Za-z0-9._-]*)'"));
    QJsonArray inspectorFields{"id"};
    for (const auto& group : {QStringLiteral("StatsExtra"), QStringLiteral("InfoExtra")}) {
      const auto prefix = QStringLiteral("Torrent.Fields.") + group + QStringLiteral(" = [");
      const auto start = javascript.indexOf(prefix);
      QVERIFY(start >= 0);
      const auto end = javascript.indexOf(QStringLiteral("];"), start + prefix.size());
      QVERIFY(end >= 0);
      auto matches = fieldName.globalMatch(javascript.mid(start + prefix.size(), end - start - prefix.size()));
      QVERIFY(matches.hasNext());
      while (matches.hasNext()) { inspectorFields.append(matches.next().captured(1)); }
    }
    const auto inspector = send(QJsonDocument(QJsonObject{{"method", "torrent-get"},
        {"arguments", QJsonObject{{"ids", QJsonArray{37}}, {"fields", inspectorFields}}}}).toJson(QJsonDocument::Compact));
    QVERIFY2(inspector.value("result") == QJsonValue("success"),
        QJsonDocument(inspector).toJson(QJsonDocument::Compact).constData());
    const auto inspected = inspector.value("arguments").toObject().value("torrents").toArray();
    QCOMPARE(inspected.size(), 1);
    const auto inspectedTorrent = inspected.first().toObject();
    QVERIFY(inspectedTorrent.value("files").isArray());
    QVERIFY(inspectedTorrent.value("peers").isArray());
    QCOMPARE(inspectedTorrent.value("activityDate"), QJsonValue(1700000999));
    const QByteArray progress = R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["sizeWhenDone","leftUntilDone","percentDone"]}})";
    const auto wantedProgress = [&] {
      const auto rows = send(progress).value("arguments").toObject().value("torrents").toArray();
      return rows.isEmpty() ? QJsonObject{} : rows.first().toObject();
    };
    const QJsonObject stopped{{"sizeWhenDone", wanted}, {"leftUntilDone", wanted}, {"percentDone", 0}};
    QCOMPARE(wantedProgress(), stopped);
    const auto peerCounts = [&] {
      const auto reply = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["peersConnected","leechers","seeders"]}})");
      const auto torrents = reply.value("arguments").toObject().value("torrents").toArray();
      return torrents.isEmpty() ? QJsonObject{} : torrents.first().toObject();
    };
    const QJsonObject stoppedPeers{{"peersConnected",0},{"leechers",0},{"seeders",-1}};
    QCOMPARE(peerCounts(),stoppedPeers);
    const auto peerRows = [&](const QByteArray& request = {}) {
      const auto reply = send(request.isEmpty()
          ? QByteArray(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["peers"]}})") : request);
      const auto rows = reply.value("arguments").toObject().value("torrents").toArray();
      return rows.isEmpty() ? QJsonValue{} : rows.first().toObject().value("peers");
    };
    QCOMPARE(peerRows(), QJsonValue(QJsonArray{}));
    QCOMPARE(peerRows(R"({"method":"torrent-get","arguments":{"ids":[25],"fields":["peers"]}})"), QJsonValue(QJsonArray{}));
    const auto invalidPeerFields = send(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["peers"],"peer-fields":[false]}})");
    QVERIFY(invalidPeerFields.value("result").toString().contains("Peer fields"));
    const auto archivedPeers = send(
        R"({"jsonrpc":"2.0","id":42,"method":"torrent_get","params":{"ids":[25],"fields":["peers_connected","leechers","seeders","peers_getting_from_us","peers_sending_to_us","webseeds_sending_to_us"]}})")
        .value("result").toObject().value("torrents");
    QCOMPARE(archivedPeers,QJsonValue(QJsonArray{QJsonObject{
        {"peers_connected",0},{"leechers",0},{"seeders",0},
        {"peers_getting_from_us",0},{"peers_sending_to_us",0},{"webseeds_sending_to_us",0}}}));
    const auto validity = [&](const QByteArray& query, const QString& result = QStringLiteral("arguments")) {
      const auto rows = send(query).value(result).toObject().value("torrents").toArray();
      return rows.isEmpty() ? QJsonObject{} : rows.first().toObject();
    };
    const auto savedActivity = validity(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["activityDate","activityDateRelative"]}})");
    const QJsonObject savedTimestamps{{"activityDate", 1700000999}, {"activityDateRelative", 1700000999}};
    QCOMPARE(savedActivity, savedTimestamps);
    const auto archivedActivity = validity(
        R"({"jsonrpc":"2.0","id":82,"method":"torrent_get","params":{"ids":[25],"fields":["activity_date","activity_date_relative"]}})",
        QStringLiteral("result"));
    const QJsonObject zeroActivity{{"activity_date", 0}, {"activity_date_relative", 0}};
    QCOMPARE(archivedActivity, zeroActivity);
    const QByteArray selectedValidity = R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["haveValid","haveUnchecked","isFinished","metadataPercentComplete"]}})";
    const QJsonObject stoppedValidity{{"haveValid", 0}, {"haveUnchecked", 0}, {"isFinished", false}, {"metadataPercentComplete", 1}};
    QCOMPARE(validity(selectedValidity), stoppedValidity);
    const QByteArray pieceAvailability =
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["desiredAvailable","haveValid"]}})";
    QCOMPARE(validity(pieceAvailability).value("desiredAvailable"), QJsonValue(0));
    const auto archiveAvailability = validity(
        R"({"jsonrpc":"2.0","id":66,"method":"torrent_get","params":{"ids":[25],"fields":["desired_available"]}})",
        QStringLiteral("result"));
    QCOMPARE(archiveAvailability.value("desired_available"), QJsonValue(0));
    const auto archivedValidity = validity(
        R"({"jsonrpc":"2.0","id":43,"method":"torrent_get","params":{"ids":[25],"fields":["have_valid","have_unchecked","is_finished","metadata_percent_complete"]}})",
        QStringLiteral("result"));
    const QJsonObject expectedArchive{{"have_valid", 32768}, {"have_unchecked", 0}, {"is_finished", true}, {"metadata_percent_complete", 1}};
    QCOMPARE(archivedValidity, expectedArchive);
    const QByteArray stats = R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["fileStats"]}})";
    const auto readStats = [&](const QByteArray& query = {}) {
      const auto rows = send(query.isEmpty() ? stats : query).value("arguments").toObject().value("torrents").toArray();
      return rows.isEmpty() ? QJsonValue{} : rows.first().toObject().value("fileStats");
    };
    const auto firstStats = [](qint64 bytes) { return QJsonObject{{"bytesCompleted", bytes}, {"wanted", true}, {"priority", 1}}; };
    const auto secondStats = [](qint64 bytes) { return QJsonObject{{"bytesCompleted", bytes}, {"wanted", false}, {"priority", 0}}; };
    QCOMPARE(readStats(), QJsonValue(QJsonArray{firstStats(0), secondStats(7)}));
    const auto control = fixture.profile + QStringLiteral("/active/") + QString::fromStdString(fixture.hash->hex()) + '/' +
        QString::fromStdString(storage::originalControlLeaf(0, storage::OriginalStorageKind::Compact)) + ".saving";
    test::write(control, QByteArray("de"));
    const auto wantedOnly = readStats(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["fileStats"],"file-fields":["wanted"]}})");
    QCOMPARE(wantedOnly, QJsonValue(QJsonArray{QJsonObject{{"wanted", true}}, QJsonObject{{"wanted", false}}}));
    const auto bytesOnly = readStats(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["fileStats"],"file-fields":["bytesCompleted"]}})");
    QCOMPARE(bytesOnly, QJsonValue(QJsonArray{QJsonObject{{"bytesCompleted", 0}}, QJsonObject{{"bytesCompleted", 7}}}));
    QVERIFY(QFile::remove(control));

    const auto unlinked = test::read(fixture.stateFile);
    const auto savedInventory = test::read(inventoryPath);
    auto originalRoot = fixture.payload + QStringLiteral("/bundle");
#ifndef _WIN32
    const auto alias = fixture.root.path() + QStringLiteral("/old-payload-parent");
    QVERIFY(QFile::link(fixture.payload, alias));
    QVERIFY(entry->replaceValue("save_dir", existing_controls_fixture::b(alias.toStdString())) &&
        inventory->replaceValue("downloads", "l" + entry->serialize() + "e"));
    test::write(inventoryPath, QByteArray::fromStdString(inventory->serialize()));
    originalRoot = alias + QStringLiteral("/bundle");
#endif
    const auto cachedRoot = fixture.root.path() + QStringLiteral("/old-canonical/bundle");
    const auto link = QByteArray("0\n") + (cachedRoot + "/first.bin").toUtf8() + '\n' +
        (cachedRoot + "/relocated.bin").toUtf8();
    const auto encoded = existing_controls_fixture::b;
    QVERIFY(attrs->replaceValue("canosavedir", encoded((originalRoot + '\n' + cachedRoot).toStdString())) &&
        attrs->replaceValue("filelinks2", "l" + encoded(link.toStdString()) + "e") &&
        metadata->replaceValue("attributes", attrs->serialize()));
    test::write(fixture.stateFile, QByteArray::fromStdString(metadata->serialize()));
    const auto linked = validity(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["files"],"file-fields":["name"]}})")
        .value("files").toArray();
    QCOMPARE(linked.size(), 2);
    const QJsonObject linkedFile{{"index", 0}, {"name", "relocated.bin"}, {"hc", "rhlvpEb"}};
    QCOMPARE(linked.first().toObject(), linkedFile);
    const auto filteredFiles = validity(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["files"],"file-fields":["name"],"file-indexes-37":[1,-1,0,1]}})")
        .value("files").toArray();
    QCOMPARE(filteredFiles.size(), 3);
    const auto second = filteredFiles.first().toObject();
    QCOMPARE(second.value("index"), QJsonValue(1));
    QCOMPARE(filteredFiles.at(1), QJsonValue(linkedFile));
    QCOMPARE(filteredFiles.last(), QJsonValue(second));
    QVERIFY(!second.value("hc").toString().isEmpty());
    const auto select = [&](QJsonValue indexes, QJsonValue hashes) {
      const auto query = QJsonDocument(QJsonObject{{"method", "torrent-get"}, {"arguments", QJsonObject{
          {"ids", QJsonArray{37}}, {"fields", QJsonArray{"files"}}, {"file-fields", QJsonArray{"name"}},
          {"file-indexes-37", indexes}, {"files-hc-37", hashes}}}}).toJson(QJsonDocument::Compact);
      return validity(query).value("files");
    };
    const auto secondHash = second.value("hc").toString();
    QCOMPARE(select(QJsonArray{1, -1, 0, 1}, QJsonArray{secondHash, "", "stale", secondHash}),
        QJsonValue(QJsonArray{linkedFile}));
    const auto bothHashes = linkedFile.value("hc").toString() + ',' + secondHash;
    QCOMPARE(select(QJsonValue(QJsonValue::Null), bothHashes), QJsonValue(QJsonArray{}));
    QCOMPARE(select(1, QJsonValue(QJsonValue::Null)), QJsonValue(QJsonArray{second}));
    QCOMPARE(select(1.5, QJsonValue(QJsonValue::Null)), QJsonValue(QJsonArray{second}));
    QCOMPARE(select(QJsonArray{1.5, -1.5, 0.5}, QJsonValue(QJsonValue::Null)),
        (QJsonValue(QJsonArray{second, linkedFile})));
    const auto filtered2 = validity(
        R"({"jsonrpc":"2.0","id":68,"method":"torrent_get","params":{"ids":[37],"fields":["files"],"file-fields":["name"],"file-indexes-37":[0]}})",
        QStringLiteral("result")).value("files");
    QCOMPARE(filtered2, QJsonValue(QJsonArray{linkedFile}));
    const auto matching2 = QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", 75}, {"method", "torrent_get"},
        {"params", QJsonObject{{"ids", QJsonArray{37}}, {"fields", QJsonArray{"files"}}, {"file-fields", QJsonArray{"name"}},
            {"file-indexes-37", 0}, {"files-hc-37", QJsonArray{linkedFile.value("hc")}}}}}).toJson(QJsonDocument::Compact);
    QCOMPARE(validity(matching2, QStringLiteral("result")).value("files"), QJsonValue(QJsonArray{}));
    const auto flat = validity(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["files"],"file-fields":["name"],"file-indexes-37":[1,0],"mapPerFile":false}})");
    QCOMPARE(flat.value("fileKeys"), QJsonValue(QJsonArray{"hc", "index", "name"}));
    QCOMPARE(flat.value("files"), QJsonValue(QJsonArray{
        QJsonArray{secondHash, 1, second.value("name")}, QJsonArray{linkedFile.value("hc"), 0, linkedFile.value("name")}}));
    const auto archiveFilter = validity(
        R"({"method":"torrent-get","arguments":{"ids":[25],"fields":["files"],"file-fields":["name"],"file-indexes-25":[10,0,-1]}})")
        .value("files").toArray();
    QCOMPARE(archiveFilter.size(), 2);
    QCOMPARE(archiveFilter.first(), archiveFilter.last());
    QCOMPARE(archiveFilter.first().toObject().value("index"), QJsonValue(0));
    QCOMPARE(archiveFilter.first().toObject().value("name"), QJsonValue("sample.bin"));
    const auto checkArchiveHash = [&](bool rpc2, const QJsonValue& known) {
      QJsonObject params{{"ids", QJsonArray{25}}, {"fields", QJsonArray{"files"}},
          {rpc2 ? "file_fields" : "file-fields", QJsonArray{rpc2 ? "bytes_completed" : "bytesCompleted"}},
          {"file-indexes-25", 0}, {"files-hc-25", QJsonArray{known}}};
      QJsonObject query{{"method", rpc2 ? "torrent_get" : "torrent-get"},
          {rpc2 ? "params" : "arguments", params}};
      if (rpc2) {
        query.insert("jsonrpc", "2.0");
        query.insert("id", 74);
      }
      return validity(QJsonDocument(query).toJson(QJsonDocument::Compact),
          rpc2 ? QStringLiteral("result") : QStringLiteral("arguments")).value("files").toArray();
    };
    const QJsonObject archiveOriginal{{"index", 0}, {"bytesCompleted", 0}};
    const auto archiveLegacy = checkArchiveHash(false, QStringLiteral("changed"));
    QCOMPARE(archiveLegacy.size(), 2);
    QCOMPARE(archiveLegacy.first(), archiveLegacy.last());
    const auto archiveRpc2 = checkArchiveHash(true, QStringLiteral("changed"));
    QCOMPARE(archiveRpc2.size(), 2);
    QCOMPARE(archiveRpc2.first(), QJsonValue(archiveOriginal));
    QCOMPARE(archiveRpc2.last().toObject().value("bytes_completed"), QJsonValue(0));
    QVERIFY(!archiveRpc2.last().toObject().contains("bytesCompleted"));
    QCOMPARE(checkArchiveHash(false, archiveLegacy.last().toObject().value("hc")), QJsonArray{archiveOriginal});
    QCOMPARE(checkArchiveHash(true, archiveRpc2.last().toObject().value("hc")), QJsonArray{archiveOriginal});
    const QString longName(100, u'f');
    const auto longLink = QByteArray("0\n") + (cachedRoot + "/first.bin").toUtf8() + '\n' +
        (cachedRoot + '/' + longName).toUtf8();
    QVERIFY(attrs->replaceValue("filelinks2", "l" + encoded(longLink.toStdString()) + "e") &&
        metadata->replaceValue("attributes", attrs->serialize()));
    test::write(fixture.stateFile, QByteArray::fromStdString(metadata->serialize()));
    QJsonArray repeatedIndex;
    for (int i = 0; i < 8100; ++i) { repeatedIndex.push_back(0); }
    const auto compact = validity(QJsonDocument(QJsonObject{{"method", "torrent-get"}, {"arguments", QJsonObject{
        {"ids", QJsonArray{37}}, {"fields", QJsonArray{"files"}}, {"file-fields", QJsonArray{"name"}},
        {"file-indexes-37", repeatedIndex}, {"mapPerFile", false}}}}).toJson(QJsonDocument::Compact));
    QCOMPARE(compact.value("fileKeys"), QJsonValue(QJsonArray{"hc", "index", "name"}));
    const auto compactRows = compact.value("files").toArray();
    QCOMPARE(compactRows.size(), 8100);
    QCOMPARE(compactRows.first().toArray().last(), QJsonValue(longName));
    QCOMPARE(compactRows.last(), compactRows.first());
    test::write(fixture.stateFile, unlinked);
    test::write(inventoryPath, savedInventory);
    const auto archived = readStats(R"({"method":"torrent-get","arguments":{"ids":[25],"fields":["fileStats"],"file-fields":["wanted"]}})");
    QCOMPARE(archived, QJsonValue(QJsonArray{secondStats(0)}));
    QCOMPARE(send(R"({"method":"torrent-start","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    const QJsonObject livePeers{{"peersConnected",1},{"leechers",1},{"seeders",0}};
    QTRY_COMPARE_WITH_TIMEOUT(peerCounts(),livePeers,10000);
#ifdef BIGLYBTC_BOUNDED_PEER_INFO_SDK
    const QByteArray filteredPeerRequest =
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["peers"],"peer-fields":["address","port","state","cc"]}})";
    const QJsonObject expectedPeer{{"address", "127.0.0.1"}, {"port", int(fixture.port())}, {"state", 30}, {"cc", ""}};
    QTRY_COMPARE_WITH_TIMEOUT(peerRows(filteredPeerRequest), QJsonValue(QJsonArray{expectedPeer}), 4000);
    QVERIFY(!fixture.boundedPeerCount(1, 0));
    QVERIFY(!fixture.boundedPeerCount(0, 1));
    QCOMPARE(fixture.boundedPeerCount(1, 1).value_or(0), std::size_t{1});
    const auto completePeer = peerRows().toArray();
    QCOMPARE(completePeer.size(), 1);
    QCOMPARE(completePeer.first().toObject().size(), 19);
    const auto fields2 = send(
        R"({"jsonrpc":"2.0","id":67,"method":"torrent_get","params":{"ids":[37],"fields":["peers"],"peer-fields":["address","isIncoming","isUTP","rateToClient","rate_to_peer"]}})");
    const auto peerTorrents2 = fields2.value("result").toObject().value("torrents").toArray();
    QCOMPARE(peerTorrents2.size(), 1);
    const auto peers2 = peerTorrents2.first().toObject().value("peers").toArray();
    QCOMPARE(peers2.size(), 1);
    const auto peer2 = peers2.first().toObject();
    QCOMPARE(peer2.size(), 4);
    QCOMPARE(peer2.value("address"), QJsonValue("127.0.0.1"));
    QCOMPARE(peer2.value("is_incoming"), QJsonValue(false));
    QVERIFY(peer2.value("is_u_t_p").isBool());
    QVERIFY(peer2.value("rate_to_client").toInteger(-1) >= 0);
    const auto ignoredPeerFields = send(
        R"({"jsonrpc":"2.0","id":69,"method":"torrent_get","params":{"ids":[37],"fields":["peers"],"peer_fields":["address"]}})");
    const auto ignoredTorrents = ignoredPeerFields.value("result").toObject().value("torrents").toArray();
    QCOMPARE(ignoredTorrents.size(), 1);
    const auto defaultPeers = ignoredTorrents.first().toObject().value("peers").toArray();
    QCOMPARE(defaultPeers.size(), 1);
    QCOMPARE(defaultPeers.first().toObject().size(), 19);
#endif
    const auto hasAvailablePieces = [&] {
      const auto pieces = validity(pieceAvailability);
      const auto desired = pieces.value("desiredAvailable").toInteger(-1);
      const auto verified = pieces.value("haveValid").toInteger(-1);
      return desired > 0 && verified >= 0 && desired + verified == wanted + sharedPieceBytes;
    };
#ifdef BIGLYBTC_RPC_PAYLOAD_CLOCK_SDK
    const auto observedTransfer = QDateTime::currentMSecsSinceEpoch();
#endif
    QTRY_VERIFY_WITH_TIMEOUT(hasAvailablePieces(), 4000);
#ifdef BIGLYBTC_RPC_PAYLOAD_CLOCK_SDK
    const QByteArray corruptRequest = R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["corruptEver"]}})";
    const auto corruptionBefore = validity(corruptRequest).value("corruptEver");
    const auto hasRecentPayloadDate = [&] {
      const auto fields = validity(
          R"({"jsonrpc":"2.0","id":83,"method":"torrent_get","params":{"ids":[37],"fields":["activity_date","activity_date_relative","have_valid"]}})",
          QStringLiteral("result"));
      const auto stamp = fields.value("activity_date").toInteger();
      const auto relative = fields.value("activity_date_relative").toInteger(1);
      const auto now = QDateTime::currentSecsSinceEpoch();
      return fields.value("have_valid").toInteger() > 0 && stamp >= now - 4 && stamp <= now &&
          relative <= 0 && relative >= -4;
    };
    QTRY_VERIFY_WITH_TIMEOUT(hasRecentPayloadDate(), 5000);
    if (corruptionBefore.isDouble()) {
      QCOMPARE(validity(corruptRequest).value("corruptEver"), corruptionBefore);
    }
#endif
    const auto activityReply = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["peersGettingFromUs","peersSendingToUs","webseedsSendingToUs"]}})");
#ifdef BIGLYBTC_PEER_TRANSFER_ACTIVITY_SDK
    const auto activity = activityReply
        .value("arguments").toObject().value("torrents").toArray().first().toObject();
    QCOMPARE(activity.value("peersGettingFromUs"), QJsonValue(0));
    QCOMPARE(activity.value("webseedsSendingToUs"), QJsonValue(0));
    const int sending = activity.value("peersSendingToUs").toInt(-1);
    QVERIFY(sending == 0 || sending == 1);
#else
    QVERIFY(activityReply.value("result").toString().contains("peer transfer activity is unavailable"));
#endif
    const QJsonObject completed{{"sizeWhenDone", wanted}, {"leftUntilDone", 0}, {"percentDone", 1}};
    QTRY_COMPARE_WITH_TIMEOUT(wantedProgress(), completed, 12000);
    QCOMPARE(readStats(), QJsonValue(QJsonArray{firstStats(wanted), secondStats(sharedPieceBytes)}));
    const QJsonObject activeValidity{{"haveValid", wanted + sharedPieceBytes}, {"haveUnchecked", 0},
        {"isFinished", false}, {"metadataPercentComplete", 1}};
    QCOMPARE(validity(selectedValidity), activeValidity);
    QCOMPARE(validity(pieceAvailability).value("desiredAvailable"), QJsonValue(0));
    qInfo("PASS original saved bytes, whole verified wanted pieces, and archived completion over RPC");
    const auto filtered = send(R"({"jsonrpc":"2.0","id":65,"method":"torrent_get","params":{"ids":[37],"fields":["file_stats"],"file_fields":["bytes_completed","wanted"]}})");
    QCOMPARE(filtered.value("id"), QJsonValue(65));
    const auto filteredRows = filtered.value("result").toObject().value("torrents").toArray();
    const QJsonArray expectedFiltered{QJsonObject{{"bytes_completed", wanted}, {"wanted", true}},
        QJsonObject{{"bytes_completed", sharedPieceBytes}, {"wanted", false}}};
    QCOMPARE(filteredRows.size(), 1);
    QCOMPARE(filteredRows.first().toObject().value("file_stats"), QJsonValue(expectedFiltered));
    qInfo("PASS original saved, active and archived file statistics in both RPC dialects");
    const auto lib = qvariant_cast<ui::Presentation>(snapshots.last().at(0));
    QVERIFY(lib && lib->items.size() == 1 && lib->items.front().providerAdmission);
    QVERIFY(lib->items.front().bytes && *lib->items.front().bytes > wanted);
    const auto rpc2 = send(R"({"jsonrpc":"2.0","id":59,"method":"torrent_get","params":{"ids":[37],"format":"table","fields":["size_when_done","left_until_done","percent_done"]}})");
    const auto table = rpc2.value("result").toObject().value("torrents");
    QCOMPARE(table, QJsonValue(QJsonArray{QJsonArray{"left_until_done", "percent_done", "size_when_done"},
        QJsonArray{0, 1, wanted}}));
    auto earliestStop = QDateTime::currentMSecsSinceEpoch();
    auto latestStop = std::numeric_limits<qint64>::max();
#ifdef BIGLYBTC_RPC_PAYLOAD_CLOCK_SDK
    const auto closingActivity = validity(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["activityDate","activityDateRelative"]}})");
    const auto activityDate = closingActivity.value("activityDate").toInteger();
    const auto relative = closingActivity.value("activityDateRelative").toInteger(1);
    QVERIFY(activityDate > 0);
    // A positive relative date reports an actual stop at RPC's one-second precision.
    // Otherwise the stop must follow the start of this RPC observation.
    if (relative > 0) {
      QCOMPARE(relative, activityDate);
      const auto stopSecond = activityDate * 1000;
      earliestStop = std::max(observedTransfer, stopSecond);
      latestStop = stopSecond + 999;
    }
#endif
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 12000);
    const auto stoppedState = core::Document::parse(test::read(fixture.stateFile).toStdString());
    const auto* stoppedAttributes = stoppedState ? stoppedState->find("attributes") : nullptr;
    const auto* stoppedParameters = stoppedAttributes ? stoppedAttributes->find("parameters") : nullptr;
    const auto* stoppedAt = stoppedParameters ? stoppedParameters->find("stats.download.last.active.time") : nullptr;
    QVERIFY(stoppedAt && stoppedAt->type == core::Node::Type::Integer);
    latestStop = std::min(latestStop, QDateTime::currentMSecsSinceEpoch());
    QVERIFY2(stoppedAt->integer >= earliestStop && stoppedAt->integer <= latestStop,
        qPrintable(QStringLiteral("Saved stop %1 is outside the transfer checkpoint interval [%2, %3]")
            .arg(stoppedAt->integer).arg(earliestStop).arg(latestStop)));
#ifdef BIGLYBTC_RPC_PAYLOAD_CLOCK_SDK
    if (corruptionBefore.isDouble()) {
      const auto stoppedInventory = core::Document::parse(test::read(inventoryPath).toStdString());
      const auto* stoppedDownloads = stoppedInventory ? stoppedInventory->find("downloads") : nullptr;
      QVERIFY(stoppedDownloads && stoppedDownloads->children.size() == 1);
      QVERIFY(!stoppedDownloads->children.front().find("BiglyBTC.badPayloadCountersLost"));
    }
#endif
    QCOMPARE(test::read(selectedPath), fixture.files[0].expected);
    QCOMPARE(test::read(skippedPath), skippedBefore);
    qInfo("PASS actual selected payload progress excludes skipped files from both RPC dialects");
  }

  void incomingTrackerCountsSurvivePeerDisconnect() {
#ifdef TORRENT_DISABLE_EXTENSIONS
    QSKIP("The selected SDK does not support the incoming handshake observer");
#else
    existing_controls_fixture::Profile fixture(false, false, false);
    auto metadata=core::Document::parse(test::read(fixture.state).toStdString());
    QVERIFY(metadata);
    auto attributes=core::Document::parse(core::encodeValue(*metadata->find("attributes")).value());
    QVERIFY(attributes&&attributes->replaceValue("Plugin.xmwebui.xmui.dl.id","i37e"));
    QVERIFY(metadata->replaceValue("attributes",attributes->serialize()));
    libtorrent::entry resume;
    resume["data"]["valid"]=1;
    resume["data"]["blocks"]=libtorrent::entry::dictionary_type{};
    resume["data"]["resume data"]=std::string(static_cast<std::size_t>(fixture.original.size()/16384),'\1');
    QVERIFY(metadata->replaceValue("resume",test::encoded(resume)));
    test::write(fixture.state,QByteArray::fromStdString(metadata->serialize()));

    const auto settingsPath=fixture.path+"/biglybt.config";
    auto settings=core::Document::parse(test::read(settingsPath).toStdString());
    QVERIFY(settings&&settings->replaceValue("TCP.Listen.Port.Enable","i1e"));
    const auto* peerPort=settings->find("TCP.Listen.Port");
    QVERIFY(peerPort&&peerPort->integer>0);
    const auto listenerPort=static_cast<quint16>(peerPort->integer);
    setListenerFields(*settings,reserveRpcPort(),false);
    test::write(settingsPath,QByteArray::fromStdString(settings->serialize()));

    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge,&app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!snapshots.empty(),10000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_COMPARE_WITH_TIMEOUT(listening.size(),1,10000);
    const auto port=static_cast<quint16>(listening.first().at(1).toUInt());
    const auto credentials="Authorization: Basic "+QByteArray("generated-user:generated-token").toBase64()+"\r\n";
    const auto request=[&](const QByteArray& json,const QByteArray& session){
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:"+QByteArray::number(port)+
          "\r\n"+credentials+session+"Content-Length: "+QByteArray::number(json.size())+"\r\n\r\n"+json;
    };
    const auto id=sessionId(exchange(port,request({},{})));
    QVERIFY(!id.isEmpty());
    const auto send=[&](const QByteArray& json){
      const auto reply=exchange(port,request(json,"X-Transmission-Session-Id: "+id+"\r\n"));
      return QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n")+4)).object();
    };
    QJsonObject trackerResponse;
    const auto row=[&]{
      trackerResponse=send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackerStats","status"]}})");
      const auto entries=trackerResponse.value("arguments").toObject().value("torrents").toArray();
      return entries.isEmpty()?QJsonObject{}:entries.first().toObject().value("trackerStats").toArray().last().toObject();
    };
    const auto connected=[&]{
      const auto response=send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["peersConnected"]}})");
      const auto entries=response.value("arguments").toObject().value("torrents").toArray();
      return entries.isEmpty()?-1:entries.first().toObject().value("peersConnected").toInt(-1);
    };
    const auto name=[](int total){
#ifdef BIGLYBTC_BOUNDED_PEER_INFO_SDK
      return QStringLiteral("Current: TCP=0, UDP=0/0; Total ever=%1").arg(total);
#else
      return QStringLiteral("Current: TCP=?, UDP=?/0; Total ever=%1").arg(total);
#endif
    };
    QCOMPARE(row().value("announce"),QJsonValue(""));
    // Peer accounting needs a running seed even when the ordinary seeding queue is idle.
    QCOMPARE(send(R"({"method":"torrent-start-now","arguments":{"ids":[37]}})").value("result"),QJsonValue("success"));
    QVERIFY2(QTest::qWaitFor([&]{return row().value("announce").toString()==name(0);},10000),
        QJsonDocument(trackerResponse).toJson(QJsonDocument::Compact).constData());

    QTcpSocket peer;
    peer.setProxy(QNetworkProxy::NoProxy);
    const auto hash=fixture.hash.bytes();
    QByteArray handshake("\x13" "BitTorrent protocol",20);
    handshake+=QByteArray(8,'\0');
    handshake.append(reinterpret_cast<const char*>(hash.data()),static_cast<qsizetype>(hash.size()));
    handshake+="-TC0001-IncomingTest";
    QCOMPARE(handshake.size(),68);
    auto unknownTorrent=handshake;
    unknownTorrent.replace(28,20,QByteArray(20,'x'));
    peer.connectToHost(QHostAddress::LocalHost,listenerPort);
    QTRY_COMPARE_WITH_TIMEOUT(peer.state(),QAbstractSocket::ConnectedState,4000);
    QCOMPARE(peer.write(unknownTorrent),qint64{68});
    QTRY_COMPARE_WITH_TIMEOUT(peer.state(),QAbstractSocket::UnconnectedState,5000);
    QCOMPARE(row().value("announce").toString(),name(0));
    for (int total=1;total<=2;++total) {
      peer.connectToHost(QHostAddress::LocalHost,listenerPort);
      QTRY_COMPARE_WITH_TIMEOUT(peer.state(),QAbstractSocket::ConnectedState,4000);
      QCOMPARE(peer.write(handshake),qint64{68});
      QTRY_COMPARE_WITH_TIMEOUT(connected(),1,5000);
      QTRY_COMPARE_WITH_TIMEOUT(row().value("announce").toString(),name(total),5000);
      peer.abort();
      QTRY_COMPARE_WITH_TIMEOUT(connected(),0,4000);
      QCOMPARE(row().value("announce").toString(),name(total));
    }
    const auto reply=send(R"({"jsonrpc":"2.0","id":71,"method":"torrent_get","params":{"ids":[37],"fields":["trackers","tracker_stats"]}})");
    const auto entries=reply.value("result").toObject().value("torrents").toArray();
    QCOMPARE(entries.size(),1);
    const auto result=entries.first().toObject();
    const auto stats=result.value("tracker_stats").toArray().last().toObject();
    const auto tracker=result.value("trackers").toArray().last().toObject();
    QCOMPARE(stats.value("host"),QJsonValue("Incoming"));
    QCOMPARE(stats.value("id"),tracker.value("id"));
    QCOMPARE(stats.value("announce"),QJsonValue(name(2)));
    QCOMPARE(stats.value("announce"),tracker.value("announce"));
    QCOMPARE(stats.value("announce_state"),QJsonValue(1));
#ifdef BIGLYBTC_BOUNDED_PEER_INFO_SDK
    QCOMPARE(stats.value("last_announce_peer_count"),QJsonValue(0)); // Loopback is LAN.
#endif
    QCOMPARE(send(R"({"method":"torrent-stop","arguments":{"ids":[37]}})").value("result"),QJsonValue("success"));
    QTRY_COMPARE_WITH_TIMEOUT(row().value("announceState"),QJsonValue(0),5000);
    QCOMPARE(row().value("announce"),QJsonValue(""));
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,10000);
#endif
  }

  void pexTrackerReportsLivePendingCountsInBothFormats() {
#ifndef BIGLYBTC_PEX_OBSERVATION_SDK
    QSKIP("The selected SDK does not expose PEX observations");
#else
    existing_controls_fixture::Profile fixture(false, false, false);
    auto metadata = core::Document::parse(test::read(fixture.state).toStdString());
    QVERIFY(metadata);
    auto attributes = core::Document::parse(core::encodeValue(*metadata->find("attributes")).value());
    QVERIFY(attributes && attributes->replaceValue("Plugin.xmwebui.xmui.dl.id", "i37e"));
    QVERIFY(metadata->replaceValue("attributes", attributes->serialize()));
    libtorrent::entry resume;
    resume["data"]["valid"] = 1;
    resume["data"]["blocks"] = libtorrent::entry::dictionary_type{};
    resume["data"]["resume data"] = std::string(static_cast<std::size_t>(fixture.original.size() / 16384), '\1');
    QVERIFY(metadata->replaceValue("resume", test::encoded(resume)));
    test::write(fixture.state, QByteArray::fromStdString(metadata->serialize()));

    const auto settingsPath = fixture.path + "/biglybt.config";
    auto settings = core::Document::parse(test::read(settingsPath).toStdString());
    QVERIFY(settings && settings->replaceValue("TCP.Listen.Port.Enable", "i1e") &&
        settings->replaceValue("Peer Source Selection Default.PeerExchange", "i1e"));
    const auto listenerPort = static_cast<quint16>(settings->find("TCP.Listen.Port")->integer);
    setListenerFields(*settings, reserveRpcPort(), false);
    test::write(settingsPath, QByteArray::fromStdString(settings->serialize()));

    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !snapshots.empty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_COMPARE_WITH_TIMEOUT(listening.size(), 1, 10000);
    const auto port = static_cast<quint16>(listening.first().at(1).toUInt());
    const auto credentials = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& body, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + credentials + session + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto call = [&](const QByteArray& body) {
      const auto wire = request(body, "X-Transmission-Session-Id: " + token + "\r\n");
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto fields = [&](bool rpc2) {
      const auto reply = call(rpc2
          ? R"({"jsonrpc":"2.0","id":71,"method":"torrent_get","params":{"ids":[37],"fields":["trackers","tracker_stats"]}})"
          : R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers","trackerStats"]}})");
      const auto torrents = reply.value(rpc2 ? "result" : "arguments").toObject().value("torrents").toArray();
      return torrents.isEmpty() ? QJsonObject{} : torrents.first().toObject();
    };
    const auto pexRow = [](const QJsonArray& rows) {
      for (const auto& value : rows) {
        const auto row = value.toObject();
        if (row.value("id") == QJsonValue(PexTrackerId)) { return row; }
      }
      return QJsonObject{};
    };
    const auto check = [&](const QString& name, int state, int selected) {
      for (const bool rpc2 : {false, true}) {
        const auto torrent = fields(rpc2);
        const auto pex = pexRow(torrent.value(rpc2 ? "tracker_stats" : "trackerStats").toArray());
        const auto tracker = pexRow(torrent.value("trackers").toArray());
        QCOMPARE(pex.size(), 26);
        QCOMPARE(pex.value("host"), QJsonValue("PEX"));
        QCOMPARE(pex.value("announce"), QJsonValue(name));
        QCOMPARE(pex.value("scrape"), QJsonValue(name));
        QCOMPARE(tracker.value("announce"), pex.value("announce"));
        QCOMPARE(tracker.value("scrape"), pex.value("scrape"));
        QCOMPARE(pex.value(rpc2 ? "announce_state" : "announceState"), QJsonValue(state));
        QCOMPARE(pex.value(rpc2 ? "last_announce_peer_count" : "lastAnnouncePeerCount"), QJsonValue(selected));
        QCOMPARE(pex.value(rpc2 ? "last_announce_succeeded" : "lastAnnounceSucceeded"), QJsonValue(selected >= 0));
      }
    };
    const auto legacyPex = [&] { return pexRow(fields(false).value("trackerStats").toArray()); };
    check({}, 0, -1);
    QCOMPARE(call(R"({"method":"torrent-start-now","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    const auto empty = QStringLiteral("Connected to 0 peers (pending: pex=0, other=0)");
    QTRY_COMPARE_WITH_TIMEOUT(legacyPex().value("announce").toString(), empty, 10000);

    using namespace test::pex_fixture;
    QTcpSocket reporter;
    const auto hash = fixture.hash.bytes();
    const QByteArray wireHash(reinterpret_cast<const char*>(hash.data()), static_cast<qsizetype>(hash.size()));
    int pexId = 0;
    try {
      pexId = openReporter(reporter, listenerPort, wireHash, "-TC0001-PexReadProbe");
    } catch (const std::runtime_error& error) {
      QFAIL(error.what());
    }
    QTcpServer candidate;
    QVERIFY(candidate.listen(QHostAddress(QStringLiteral("127.0.0.2")), 0));
    const auto endpoint = [](const QHostAddress& ip, quint16 peerPort) {
      QByteArray address(6, '\0');
      qToBigEndian(ip.toIPv4Address(), address.data());
      qToBigEndian(peerPort, address.data() + 4);
      return address.toStdString();
    };
    // Reporting an existing connection contributes to the advertised count with no new attempt.
    const auto existing = endpoint(reporter.localAddress(), reporter.localPort());
    libtorrent::entry add;
    add["added"] = existing;
    add["added.f"] = std::string(1, '\0');
    const auto advertise = extended(pexId, add);
    QCOMPARE(reporter.write(advertise), advertise.size());
    const auto pending = QStringLiteral("Connected to 1 peers (pending: pex=1, other=0)");
    QVERIFY(QTest::qWaitFor([&] { return legacyPex().value("announce").toString() == pending; }, 13000));
    check(pending, 1, 0);
    QVERIFY(!candidate.hasPendingConnections());

    add["dropped"] = existing;
    add["added"] = endpoint(candidate.serverAddress(), candidate.serverPort());
    const auto replace = extended(pexId, add);
    QCOMPARE(reporter.write(replace), replace.size());
    QTRY_VERIFY_WITH_TIMEOUT(candidate.hasPendingConnections(), 9000);
    const auto consumed = QStringLiteral("Connected to 1 peers (pending: pex=0, other=0)");
    QVERIFY(QTest::qWaitFor([&] { return legacyPex().value("announce").toString() == consumed; }, 4000));
    check(consumed, 1, 1);

    QCOMPARE(call(R"({"method":"torrent-stop","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    QTRY_COMPARE_WITH_TIMEOUT(legacyPex().value("announce"), QJsonValue(""), 5000);
    check({}, 0, -1);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 10000);
#endif
  }

  void trackerSourceIdsSurviveProviderChanges() {
    test::OwnedEngineFixture fixture(false);
    saveId(fixture, 37);
    saveListener(fixture, false);
    auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease && fixture.hash);
    auto presentation = std::make_shared<ui::LibraryPresentation>();
    presentation->revision = 1;
    auto& torrent = presentation->items.emplace_back();
    torrent.hash = QString::fromStdString(fixture.hash->hex());
    engine::TorrentDetails details;
    details.storedTrackers.emplace().announce = "http://127.0.0.1:1/announce";
    details.trackerTerminals.emplace();
    app::LocalRpcService rpc(*lease, "xmwebui", [&] { return presentation; }, {}, {}, {},
        [&](const core::TorrentHash& hash, engine::CurrentTorrentFileQuery query)
            -> std::optional<engine::CurrentTorrentDetails> {
          if (hash != *fixture.hash || !query.storedTrackers) { return {}; }
          return engine::CurrentTorrentDetails{details, torrent.providerAdmission};
        }, {}, {}, {}, {}, {}, {}, {}, {});
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && rpc.start(0, std::move(*credentials)));
    const auto port = rpc.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& body, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";

    enum class IncomingState { Inactive, AwaitingActivation, Running };
    enum class PexState { Stopped, Active, Disabled, Private, Unavailable };
    struct Providers { bool webSeeds, azureus, mainline; IncomingState incoming; PexState pex; bool announceHistory = false; };
    for (const auto [webSeeds, azureus, mainline, incoming, pex, announceHistory] : {
        Providers{true, false, false, IncomingState::Inactive, PexState::Stopped},
        Providers{true, true, true, IncomingState::Running, PexState::Active},
        Providers{false, false, true, IncomingState::AwaitingActivation, PexState::Disabled},
        Providers{false, true, true, IncomingState::Inactive, PexState::Stopped, true},
        Providers{false, true, false, IncomingState::Running, PexState::Private},
        Providers{false, true, false, IncomingState::Inactive, PexState::Stopped},
        Providers{true, false, false, IncomingState::Inactive, PexState::Unavailable}}) {
      details.rpcWebSeeds.reset();
      details.rpcAzureusDht.reset();
      details.rpcMainlineScrape.reset();
      const bool running = incoming == IncomingState::Running;
      const bool announced = running || announceHistory;
      const auto& url = details.storedTrackers->announce;
      details.stoppedTrackerScrapes[url] = {1700000020, 1700000620, 8, 9, 15, false};
      const std::string alternate = "http://127.0.0.1:2/announce";
      details.storedTrackers->tiers = {{url, alternate}};
      details.stoppedTrackerScrapes[alternate] = {1700000010, 1700000700, -1, -1, -1, announceHistory};
      details.trackerHelperActive = running;
      details.trackerTerminals->clear();
      if (running) {
        auto& terminal = (*details.trackerTerminals)[url];
        terminal.completedNanos = 1;
        terminal.completedSeconds = 1700000120;
        terminal.succeeded = true;
        terminal.result = "OK";
        terminal.seeders = 0;
      }
      torrent.providerAdmission = running ? 41 : 0;
      details.rpcIncoming = {.enabled = true, .running = running,
          .awaitingActivation = incoming == IncomingState::AwaitingActivation,
          .total = running ? std::optional<std::int64_t>{5} : std::nullopt,
          .tcp = running ? std::optional{1} : std::nullopt, .utp = running ? std::optional{2} : std::nullopt};
      const bool pexRunning = pex != PexState::Stopped;
      const bool pexEnabled = pex == PexState::Active || pex == PexState::Unavailable;
      details.privateTorrent = pex == PexState::Private;
      details.rpcPex = {.running = pexRunning, .enabled = pexEnabled};
      if (pexRunning && pex != PexState::Unavailable) {
        details.rpcPex.counts = engine::RpcPexCounts{2, 4, 3, 11};
      }
      details.rpcTrackerPeerCache.reset();
      QString cacheName = QStringLiteral("Peer cache");
      if (pex == PexState::Active || pex == PexState::Disabled) {
        details.rpcTrackerPeerCache = engine::RpcTrackerPeerCache{5, 3, pex == PexState::Active};
        cacheName = QStringLiteral("Peer cache: used=5");
      }
      QJsonObject expected{{"127.0.0.1", 1}, {cacheName, PeerCacheTrackerId},
          {"Incoming", IncomingTrackerId}, {"PEX", PexTrackerId}};
      if (webSeeds) {
        details.rpcWebSeeds = engine::RpcWebSeeds{{"http://127.0.0.1:1/seed"}, true};
        expected.insert("HTTP Seeds", HttpSeedTrackerId);
      }
      if (azureus) {
        details.rpcAzureusDht = engine::RpcAzureusDht{2, 3, announced?5:-1, announced?1700000000:0, 0, running};
        expected.insert("DHT", AzureusDhtTrackerId);
      }
      if (mainline) {
        details.rpcMainlineScrape = engine::RpcMainlineScrape{7, 11, 1700000001, running,
            announced ? 3 : -1, announced ? 1700000900 : 0};
        expected.insert("Plugin", MainlineDhtTrackerId);
      }
      for (const bool jsonrpc2 : {false, true}) {
        const QByteArray body = jsonrpc2
            ? R"({"jsonrpc":"2.0","id":88,"method":"torrent_get","params":{"ids":[37],"fields":["trackers","tracker_stats"]}})"
            : R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers","trackerStats"]}})";
        const auto wire = request(body, session);
        const auto response = QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
        const auto torrents = response.value(jsonrpc2 ? "result" : "arguments").toObject().value("torrents").toArray();
        QVERIFY2(torrents.size() == 1, QJsonDocument(response).toJson(QJsonDocument::Compact).constData());
        const auto torrentFields = torrents.first().toObject();
        const auto stats = torrentFields.value(jsonrpc2 ? "tracker_stats" : "trackerStats").toArray();
        const auto trackers = torrentFields.value("trackers").toArray();
        QCOMPARE(stats.size(), expected.size());
        QCOMPARE(trackers.size(), stats.size());
        const auto primary = stats.first().toObject();
        QCOMPARE(primary.value(jsonrpc2 ? "seeder_count" : "seederCount"), QJsonValue(running ? 0 : 8));
        QCOMPARE(primary.value(jsonrpc2 ? "leecher_count" : "leecherCount"), QJsonValue(9));
        QCOMPARE(primary.value(jsonrpc2 ? "download_count" : "downloadCount"), QJsonValue(15));
        QCOMPARE(primary.value(jsonrpc2 ? "last_announce_time" : "lastAnnounceTime"),
            QJsonValue(running ? 1700000120 : 1700000020));
        QCOMPARE(primary.value(jsonrpc2 ? "last_announce_result" : "lastAnnounceResult"),
            QJsonValue(running ? "OK" : announceHistory ? "Scrape Error" : "Scrape OK"));
        const auto incomingStats = stats.last().toObject();
        QCOMPARE(incomingStats.value("host"), QJsonValue("Incoming"));
        QCOMPARE(incomingStats.value(jsonrpc2 ? "announce_state" : "announceState"),
            QJsonValue(incoming == IncomingState::Inactive ? 0 : 1));
        QCOMPARE(incomingStats.value(jsonrpc2 ? "last_announce_peer_count" : "lastAnnouncePeerCount"),
            QJsonValue(running ? 1 : -1));
        const QJsonValue incomingName(running ? "Current: TCP=1, UDP=2/0; Total ever=5" : "");
        QCOMPARE(incomingStats.value("announce"), incomingName);
        QCOMPARE(trackers.last().toObject().value("announce"), incomingName);
        const auto cacheStats = stats.at(1).toObject();
        QCOMPARE(cacheStats.value("announce"), QJsonValue(cacheName));
        QCOMPARE(cacheStats.value("scrape"), QJsonValue(cacheName));
        QCOMPARE(cacheStats.value(jsonrpc2 ? "announce_state" : "announceState"),
            QJsonValue(pex == PexState::Active ? 1 : 0));
        QCOMPARE(cacheStats.value(jsonrpc2 ? "last_announce_peer_count" : "lastAnnouncePeerCount"),
            QJsonValue(pex == PexState::Active ? 3 : -1));
        const auto pexStats = stats.at(stats.size() - 2).toObject();
        QCOMPARE(pexStats.value("host"), QJsonValue("PEX"));
        QCOMPARE(pexStats.value(jsonrpc2 ? "announce_state" : "announceState"), QJsonValue(pexEnabled ? 1 : 0));
        QCOMPARE(pexStats.value(jsonrpc2 ? "last_announce_peer_count" : "lastAnnouncePeerCount"),
            QJsonValue(pex == PexState::Active ? 11 : -1));
        QCOMPARE(pexStats.value(jsonrpc2 ? "last_announce_result" : "lastAnnounceResult"),
            QJsonValue(pex == PexState::Private ? "Private" : ""));
        const auto expectedPexName = !pexRunning ? "" : pex == PexState::Unavailable
            ? "Connected to ? peers (pending: pex=?, other=?)" : "Connected to 2 peers (pending: pex=4, other=3)";
        QCOMPARE(pexStats.value("announce"), QJsonValue(expectedPexName));
        QJsonObject ids;
        for (qsizetype i = 0; i < stats.size(); ++i) {
          const auto row = stats.at(i).toObject();
          QCOMPARE(row.value("id"), trackers.at(i).toObject().value("id"));
          if (row.value("id") == QJsonValue(AzureusDhtTrackerId)) {
            QCOMPARE(row.value("host"), QJsonValue("DHT"));
            QCOMPARE(row.value(jsonrpc2 ? "announce_state" : "announceState"), QJsonValue(running ? 1 : 0));
            QCOMPARE(row.value(jsonrpc2 ? "last_announce_peer_count" : "lastAnnouncePeerCount"),
                QJsonValue(announced ? 5 : -1));
            QCOMPARE(row.value(jsonrpc2 ? "last_announce_time" : "lastAnnounceTime"),
                QJsonValue(announced ? 1700000000 : 0));
            QCOMPARE(row.value(jsonrpc2 ? "last_announce_succeeded" : "lastAnnounceSucceeded"), QJsonValue(announced));
            QCOMPARE(row.value(jsonrpc2 ? "next_announce_time" : "nextAnnounceTime"), QJsonValue(0));
          }
          if (row.value("id") == QJsonValue(MainlineDhtTrackerId)) {
            QCOMPARE(row.value("announce"), QJsonValue(announced ? "mlDHT 7/11/3" : "mlDHT 7/11"));
            QCOMPARE(trackers.at(i).toObject().value("announce"), row.value("announce"));
            QCOMPARE(row.value(jsonrpc2 ? "seeder_count" : "seederCount"), QJsonValue(7));
            QCOMPARE(row.value(jsonrpc2 ? "leecher_count" : "leecherCount"), QJsonValue(11));
            QCOMPARE(row.value(jsonrpc2 ? "announce_state" : "announceState"), QJsonValue(running ? 1 : 0));
            QCOMPARE(row.value(jsonrpc2 ? "last_announce_peer_count" : "lastAnnouncePeerCount"),
                QJsonValue(announced ? 3 : -1));
            QCOMPARE(row.value(jsonrpc2 ? "last_announce_time" : "lastAnnounceTime"), QJsonValue(1700000001));
            QCOMPARE(row.value(jsonrpc2 ? "last_announce_succeeded" : "lastAnnounceSucceeded"), QJsonValue(announced));
            QCOMPARE(row.value(jsonrpc2 ? "next_announce_time" : "nextAnnounceTime"), QJsonValue(announced ? 1700000900 : 0));
          }
          ids.insert(row.value("host").toString(), row.value("id"));
        }
        QCOMPARE(ids, expected);
      }
    }
  }

  void pairingUsesFullModeAndOriginalCredentials() {
    test::OwnedEngineFixture fixture(false);
    saveListener(fixture, false);
    const auto path = fixture.profile + "/biglybt.config";
    auto settings = core::Document::parse(test::read(path).toStdString());
    QVERIFY(settings && settings->replaceValue("pairing.accesscode", "5:OWNED"));
    test::write(path, QByteArray::fromStdString(settings->serialize()));
    const auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease);
    bool full = true;
    auto presentation = std::make_shared<ui::LibraryPresentation>();
    presentation->revision = 1;
    app::LocalRpcService rpc(*lease, "xmwebui", [&] { return presentation; }, {}, {},
        [&](const storage::ConfigFile&) { return full; }, {}, {}, {}, {}, {}, {}, {}, {}, {});
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && rpc.start(0, std::move(*credentials)));
    const auto port = rpc.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& method, const QByteArray& target, const QByteArray& body,
                             const QByteArray& session = {}, bool authorize = true) {
      return exchange(port, method + ' ' + target + " HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + (authorize ? basic : QByteArray{}) + session + "Content-Length: " +
          QByteArray::number(body.size()) + "\r\n\r\n" + body);
    };
    const auto token = sessionId(request("POST", "/transmission/rpc", {}));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto payload = [](const QByteArray& wire) { return wire.mid(wire.indexOf("\r\n\r\n") + 4); };
    const auto call = [&](const QByteArray& body) { return request("POST", "/transmission/rpc", body, session); };
    const auto result = [&](const QByteArray& wire, const char* key) {
      return QJsonDocument::fromJson(payload(wire)).object().value(key);
    };
    const auto legacyStatus = R"({"method":"vuze-pairing","arguments":{"cmd":"status"}})";
    const auto modernStatus = R"({"jsonrpc":"2.0","id":7,"method":"vuze_pairing","params":{"cmd":"status"}})";
    QCOMPARE(result(call(legacyStatus), "arguments"),
        QJsonValue(QJsonObject{{"enabled", false}, {"srp_enabled", false}, {"status", "Disabled"}}));
    full = false;
    QVERIFY(call(modernStatus).startsWith("HTTP/1.1 403"));
    QVERIFY(call(R"({"method":"vuze-pairing","arguments":{"cmd":"set-enabled","enabled":true}})").startsWith("HTTP/1.1 403"));
    full = true;
    const QByteArray create = "/pairing/tunnel/create?ac=OWNED&sid=xmwebui";
    QVERIFY(request("GET", create, {}, session, false).startsWith("HTTP/1.1 401"));
    QVERIFY(request("GET", create, {}).startsWith("HTTP/1.1 409"));
    QVERIFY(request("GET", create, {}, session).startsWith("HTTP/1.1 503"));
    QCOMPARE(result(call(R"({"method":"vuze-pairing","arguments":{"cmd":"set-enabled","enabled":true}})"), "result"),
        QJsonValue("success"));
    QCOMPARE(result(call(R"({"method":"vuze-pairing","arguments":{"cmd":"set-srp-enabled","enabled":true}})"), "result"),
        QJsonValue("Password required when enabling SRP"));
    const QByteArray password = "generated pairing secret";
    QCOMPARE(result(call(R"({"method":"vuze-pairing","arguments":{"cmd":"set-srp-enabled","enabled":true,"password":"generated pairing secret"}})"),
        "result"), QJsonValue("success"));
    const auto status = result(call(modernStatus), "result").toObject();
    QCOMPARE(status.value("access_code"), QJsonValue("OWNED"));
    QCOMPARE(status.value("srp_status"), QJsonValue("Local tunnel ready"));
    const auto raw = test::read(path);
    const auto after = core::Document::parse(raw.toStdString());
    QVERIFY(after && after->find("Plugin.default.pairing.enable") && after->find("Plugin.default.pairing.enable")->integer == 1);
    QVERIFY(after->find("Plugin.default.pairing.srp.enable") && after->find("Plugin.default.pairing.srp.enable")->integer == 1);
    QVERIFY(after->find("core.crypto.srp.def.salt") && after->find("core.crypto.srp.def.salt")->bytes.size() == 16);
    QVERIFY(after->find("core.crypto.srp.def.verifier") &&
        !after->find("core.crypto.srp.def.verifier")->bytes.empty() &&
        after->find("core.crypto.srp.def.verifier")->bytes.size() <= 385);
    QVERIFY(!raw.contains(password));

    QVERIFY(request("GET", "/pairing/tunnel/create?ac=WRONG&sid=xmwebui", {}, session).startsWith("HTTP/1.1 403"));
    auto challenge = result(request("GET", create, {}, session), "result").toObject();
    QVERIFY(challenge.contains("srp_salt") && challenge.contains("srp_b"));
    const auto url = QUrl(challenge.value("url").toString());
    QCOMPARE(url.host(), QStringLiteral("127.0.0.1"));
    QCOMPARE(url.port(), int(port));
    QVERIFY(url.path().startsWith(u"/pairing/tunnel/id/"));
    const auto target = url.path().toLatin1();
    QVERIFY(request("POST", target, QByteArray(32, '\x17'), session).startsWith("HTTP/1.1 403"));

    const auto java = qEnvironmentVariable("BIGLYBTC_PAIRING_ORIGINAL_JAVA");
    const auto classpath = qEnvironmentVariable("BIGLYBTC_PAIRING_ORIGINAL_CLASSPATH");
    const auto modulus = qEnvironmentVariable("BIGLYBTC_PAIRING_ORIGINAL_MODULUS");
    if (!java.isEmpty() && !classpath.isEmpty() && !modulus.isEmpty()) {
      QProcess client;
      client.start(java, {"-cp", classpath, "PairingTunnelClient", modulus, challenge.value("srp_salt").toString(),
          challenge.value("srp_b").toString(), url.toString(), QString::fromLatin1(password)});
      QVERIFY(client.waitForStarted(4000));
      QByteArray messages;
      QVERIFY(QTest::qWaitFor([&] { messages += client.readAllStandardOutput(); return messages.count('\n') >= 5; }, 6000));
      const auto fields = messages.split('\n');
      const auto activate = target + "?srp_a=" + fields[0].trimmed() + "&enc_iv=" + fields[1].trimmed() +
          "&enc_data=" + fields[2].trimmed();
      QCOMPARE(result(request("GET", activate, {}, session), "result").toObject().value("state"), QJsonValue("activated"));
      QVERIFY(request("GET", activate, {}, session).startsWith("HTTP/1.1 403"));
      for (const auto& encoded : {fields[3], fields[4]}) {
        const auto reply = request("POST", target, QByteArray::fromHex(encoded.trimmed()), session);
        QVERIFY(reply.startsWith("HTTP/1.1 200"));
        QVERIFY(reply.toLower().contains("content-type: application/octet-stream"));
        QVERIFY(client.write(payload(reply).toHex() + '\n') > 0);
      }
      QVERIFY(client.waitForFinished(6000) && client.exitCode() == 0);
      const auto responses = client.readAllStandardOutput().split('\n');
      QVERIFY(responses.size() >= 2);
      QCOMPARE(QJsonDocument::fromJson(responses[0]).object().value("arguments").toObject().value("access_code"),
          QJsonValue("OWNED"));
      const auto modern = QJsonDocument::fromJson(responses[1]).object();
      QCOMPARE(modern.value("id"), QJsonValue(24));
      QCOMPARE(modern.value("result").toObject().value("srp_status"), QJsonValue("Local tunnel ready"));
    }
    QCOMPARE(result(call(R"({"jsonrpc":"2.0","id":9,"method":"vuze_pairing","params":{"cmd":"set-srp-enabled","enabled":false}})"),
        "result"), QJsonValue(QJsonObject{}));
    QVERIFY(request("POST", target, QByteArray(32, '\x17'), session).startsWith("HTTP/1.1 503"));
  }

  void diskSpaceAndGlobalTransferCommandsUseTheLocalHost() {
    test::OwnedEngineFixture fixture(false);
    saveListener(fixture, false);
    auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease && fixture.hash);
    auto presentation = std::make_shared<ui::LibraryPresentation>();
    presentation->revision = 7;
    auto& stopped = presentation->items.emplace_back();
    stopped.hash = QString::fromStdString(fixture.hash->hex());
    stopped.actionMask = ui::downloadActionBit(core::DownloadAction::Start);
    auto& running = presentation->items.emplace_back();
    running.hash = QString(40, u'A');
    running.actionMask = ui::downloadActionBit(core::DownloadAction::Stop);
    presentation->items.emplace_back().hash = QString(40, u'B');
    bool full = true;
    std::vector<core::DownloadAction> effects;
    app::LocalRpcService rpc(*lease, "xmwebui", [&] { return presentation; }, {}, {},
        [&](const storage::ConfigFile&) { return full; }, {}, {}, {},
        [&](ui::DownloadTargets targets, core::DownloadAction action, bool all) -> std::expected<void, storage::Error> {
          const auto& expected = presentation->items[action == core::DownloadAction::Start ? 0 : 1];
          if (!all || targets.size() != 1 || targets.front() != ui::Target{expected.hash, 7}) {
            return std::unexpected(storage::Error{storage::ErrorCode::Conflict, "Unexpected transfer targets"});
          }
          effects.push_back(action);
          return {};
        }, {}, {}, {}, {}, {});
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && rpc.start(0, std::move(*credentials)));
    const auto port = rpc.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& body, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto submit = [&](const QJsonObject& object) {
      return request(QJsonDocument(object).toJson(QJsonDocument::Compact), session);
    };
    const auto read = [](const QByteArray& wire) {
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto path = fixture.profile + "/not-created/another-directory";
    full = false;
    for (const bool rpc2 : {false, true}) {
      const auto arguments = QJsonObject{{"path", path}};
      const auto query = rpc2 ? QJsonObject{{"jsonrpc", "2.0"}, {"id", 3}, {"method", "free_space"}, {"params", arguments}}
          : QJsonObject{{"method", "free-space"}, {"arguments", arguments}};
      const auto fields = read(submit(query)).value(rpc2 ? "result" : "arguments").toObject();
      QCOMPARE(fields.value("path"), QJsonValue(path));
      QVERIFY(fields.value(rpc2 ? "size_bytes" : "size-bytes").toInteger(-1) >= 0);
      if (rpc2) { QCOMPARE(fields.value("size_bytes"), fields.value("size-bytes")); }
    }
    QVERIFY(request(R"({"method":"torrent-start-all"})", session).startsWith("HTTP/1.1 403"));
    QVERIFY(effects.empty());
    full = true;
    QCOMPARE(read(request(R"({"method":"torrent-start-all"})", session)).value("result"), QJsonValue("success"));
    QCOMPARE(read(request(R"({"jsonrpc":"2.0","id":4,"method":"torrent_stop_all"})", session)).value("result"),
        QJsonValue(QJsonObject{}));
    QCOMPARE(effects, (std::vector{core::DownloadAction::Start, core::DownloadAction::Stop}));
    QVERIFY(!QFileInfo::exists(path));
  }

  void subscriptionReadStatusUsesTheOwnedHistory_data() {
    QTest::addColumn<bool>("viewOnly");
    QTest::newRow("full") << false;
    QTest::newRow("view") << true;
  }

  void subscriptionReadStatusUsesTheOwnedHistory() {
    QFETCH(bool, viewOnly);
    existing_controls_fixture::Profile fixture(false, false, false);
    const auto signedFixture = test::read(QFINDTESTDATA("fixtures/subscription-rpc-edit.hex")).split('\n');
    QVERIFY(signedFixture.size() >= 4 && signedFixture[0].size() == 16 && signedFixture[1].size() == 20);
    const auto id = QString::fromLatin1(signedFixture[0]);
    const auto stem = fixture.path + "/subs/" + QString::fromLatin1(signedFixture[1]);
    QVERIFY(QDir().mkpath(fixture.path + "/subs"));
    test::write(stem + ".biglybt", QByteArray::fromHex(signedFixture[3]));
    test::write(fixture.path + "/subscriptions.config", QByteArray::fromHex(signedFixture[2]));
    const auto settingsPath = fixture.path + "/biglybt.config";
    auto settings = core::Document::parse(test::read(settingsPath).toStdString());
    QVERIFY(settings && settings->replaceValue("TCP.Listen.Port.Enable", "i1e"));
    setListenerFields(*settings, reserveRpcPort(), viewOnly);
    test::write(settingsPath, QByteArray::fromStdString(settings->serialize()));

    libtorrent::entry first, second, history;
    first["key"] = "owned-res1";
    first["read"] = 0;
    first["result_json"] = R"({"n":"First result","opaque":"preserved"})";
    second["key"] = "owned-res2";
    second["read"] = 1;
    second["result_json"] = R"({"n":"Second result"})";
    history["results"] = libtorrent::entry::list_type{first, second};
    const auto resultsPath = stem + ".results";
    const auto before = QByteArray::fromStdString(test::encoded(history));
    test::write(resultsPath, before);

    app::SessionBridge bridge;
    QSignalSpy ready(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy endpoints(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !ready.isEmpty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc(viewOnly ? "generated-xmwebui" : "xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 10000);
    QVERIFY2(endpoints.size() == 1, messages.isEmpty() ? "" : qPrintable(messages.last().first().toString()));
    const auto port = static_cast<quint16>(endpoints.last().at(1).toUInt());
    QVERIFY(port);
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) + "\r\n" +
          basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto send = [&](const QJsonObject& call) { return request(QJsonDocument(call).toJson(QJsonDocument::Compact), session); };
    const auto response = [](const QByteArray& wire) {
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    constexpr auto firstId = "N53W4ZLEFVZGK4ZR";
    constexpr auto secondId = "N53W4ZLEFVZGK4ZS";
    const auto changes = [&](bool firstRead) {
      const QJsonObject edits{{firstId, QJsonObject{{"subs_is_read", firstRead}}},
          {secondId, QJsonObject{{"subs_is_read", !firstRead}}}, {"missing-result", QJsonObject{{"subs_is_read", true}}}};
      const QJsonObject resultChanges{{"results", edits}};
      return QJsonObject{{"ids", QJsonObject{{id, resultChanges}, {"missing-subscription", resultChanges}}}};
    };
    if (!viewOnly) {
      const QJsonObject invalid{{firstId, QJsonObject{{"subs_is_read", true}}},
          {secondId, QJsonObject{{"subs_is_read", "false"}}}};
      const QJsonObject arguments{{"ids", QJsonObject{{id, QJsonObject{{"results", invalid}}}}}};
      const auto rejected = response(send(QJsonObject{{"method", "subscription-set"}, {"arguments", arguments}}));
      QVERIFY(rejected.value("result").toString().contains("boolean read status"));
      QCOMPARE(test::read(resultsPath), before);
    }
    const auto writeRequest = QJsonObject{{"jsonrpc", "2.0"}, {"id", 12}, {"method", "subscription_set"}, {"params", changes(true)}};
    const auto wire = send(writeRequest);
    if (viewOnly) {
      QVERIFY(wire.startsWith("HTTP/1.1 403 "));
      QCOMPARE(test::read(resultsPath), before);
    } else {
      const auto reply = response(wire);
      QCOMPARE(reply.value("id"), QJsonValue(12));
      const auto receipts = reply.value("result").toObject();
      QCOMPARE(receipts.value("missing-subscription"), QJsonValue("Error: Not Found"));
      const auto edited = receipts.value(id).toObject();
      QVERIFY2(!edited.isEmpty(), QJsonDocument(reply).toJson(QJsonDocument::Compact).constData());
      QCOMPARE(edited.value("resultsCount"), QJsonValue(2));
      const auto query = QJsonObject{{"ids", id}, {"fields", QJsonArray{"results"}},
          {"results-fields", QJsonArray{"subs_id", "subs_is_read", "opaque"}}};
      const auto read = response(send(QJsonObject{{"method", "subscription-get"}, {"arguments", query}}));
      const QJsonArray expected{QJsonObject{{"subs_id", firstId}, {"subs_is_read", true}, {"opaque", "preserved"}},
          QJsonObject{{"subs_id", secondId}, {"subs_is_read", false}}};
      QCOMPARE(read.value("arguments").toObject().value("subscriptions").toObject().value(id).toObject().value("results"),
          QJsonValue(expected));
      const auto restored = response(send(QJsonObject{{"method", "subscription-set"}, {"arguments", changes(false)}}));
      QCOMPARE(restored.value("result"), QJsonValue("success"));
      QCOMPARE(restored.value("arguments").toObject().value(id).toObject().value("resultsCount"), QJsonValue(2));
      QCOMPARE(test::read(resultsPath), before);
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
  }

  void editManualTagsThroughTheOwnedSource_data() {
    QTest::addColumn<bool>("viewOnly");
    QTest::newRow("full") << false;
    QTest::newRow("view") << true;
  }

  void editManualTagsThroughTheOwnedSource() {
    QFETCH(bool, viewOnly);
    existing_controls_fixture::Profile fixture(false, false, false);
    const auto settingsPath = fixture.path + "/biglybt.config";
    auto settings = core::Document::parse(test::read(settingsPath).toStdString());
    QVERIFY(settings && settings->replaceValue("TCP.Listen.Port.Enable", "i1e") &&
        settings->replaceValue("tag.manager.pub.default", "i0e"));
    setListenerFields(*settings, reserveRpcPort(), viewOnly);
    test::write(settingsPath, QByteArray::fromStdString(settings->serialize()));
    libtorrent::entry original;
    original["3"]["41"]["n"] = "Original";
    original["3"]["41"]["c"]["future"] = "opaque";
    QCOMPARE(fixture.hash.hex(), std::string("BEB71B77C480BDBE2BC6D05AFD4C30D3D4971898"));
    original["3"]["41"]["o"] = libtorrent::entry::list_type{libtorrent::entry("X23RW56EQC634K6G2BNP2TBQ2PKJOGEY")};
    original["3"]["c"]["I4"]["x"] = 1; // Original exclusive group named G.
    const auto tagsPath = fixture.path + "/tag.config";
    const auto before = QByteArray::fromStdString(test::encoded(original));
    test::write(tagsPath, before);

    app::SessionBridge bridge;
    QSignalSpy ready(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy endpoints(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !ready.isEmpty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc(viewOnly ? "generated-xmwebui" : "xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && endpoints.size() == 1, 10000);
    const auto port = static_cast<quint16>(endpoints.last().at(1).toUInt());
    QVERIFY(port);
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) + "\r\n" +
          basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto rpc = [&](const QByteArray& json) {
      const auto wire = request(json, session);
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    const QByteArray policyFields = QByteArrayLiteral(
        R"({"jsonrpc":"2.0","id":6,"method":"tags_get_list","params":)"
        R"({"fields":["name","canBePublic","public","auto_add","auto_remove"]}})");
    const auto initialPolicy = rpc(policyFields).value("result").toObject().value("tags").toArray();
    const QJsonObject initialTag{{"name", "Original"}, {"canBePublic", true}, {"public", false},
        {"auto_add", false}, {"auto_remove", false}};
    QCOMPARE(initialPolicy, QJsonArray{initialTag});
    const QByteArray create = QByteArrayLiteral(
        R"({"method":"tags-add","arguments":{"name":"New β","group":"Work","color":"#aB3","public":true,)"
        R"json("constraint":{"text":"isPrivate()","enabled":false}}})json");
    const QByteArray update = R"({"jsonrpc":"2.0","id":2,"method":"tags_set","params":{"uid":12884901929,"name":"Updated","color":"#112233bb"}})";
    const QByteArray enableConstraint = QByteArrayLiteral(
        R"({"jsonrpc":"2.0","id":4,"method":"tags_set","params":{"uid":12884901931,"public":true,)"
        R"json("constraint":{"text":"isPrivate()","mode":"am=1;","enabled":true}}})json");
    if (viewOnly) {
      QVERIFY(request(create, session).startsWith("HTTP/1.1 403 "));
      QVERIFY(request(update, session).startsWith("HTTP/1.1 403 "));
      QVERIFY(request(enableConstraint, session).startsWith("HTTP/1.1 403 "));
      QCOMPARE(test::read(tagsPath), before);
    } else {
      const auto denied = rpc(R"({"method":"tags-set","arguments":{"uid":12884901929,"name":"Do not save","group":"G"}})");
      QVERIFY(denied.value("result").toString() != QStringLiteral("success"));
      QCOMPARE(test::read(tagsPath), before);
      const auto needsConfirmation = rpc(
          R"json({"method":"tags-set","arguments":{"uid":12884901929,"name":"Do not save","constraint":{"text":"isPrivate()"}}})json");
      QVERIFY(needsConfirmation.value("result").toString().contains(QStringLiteral("requires confirmation")));
      QCOMPARE(test::read(tagsPath), before);
      const auto created = rpc(create);
      QCOMPARE(created.value("result"), QJsonValue("success"));
      const auto tag = created.value("arguments").toObject();
      QCOMPARE(tag.value("id"), QJsonValue(43));
      QCOMPARE(tag.value("name"), QJsonValue(QStringLiteral("New β")));
      QCOMPARE(tag.value("group"), QJsonValue("Work"));
      QCOMPARE(tag.value("color"), QJsonValue("#a00030"));
      QCOMPARE(tag.value("public"), QJsonValue(true));
      QCOMPARE(tag.value("count"), QJsonValue(0));
      const QJsonObject inactive{{"text", "isPrivate()"}, {"mode", "am=0;"}, {"enabled", false}};
      QCOMPARE(tag.value("constraint"), QJsonValue(inactive));
      const auto repeated = rpc(create).value("arguments").toObject();
      QCOMPARE(repeated.value("uid"), tag.value("uid"));
      const auto updated = rpc(update);
      QCOMPARE(updated.value("id"), QJsonValue(2));
      const auto changed = updated.value("result").toObject();
      QCOMPARE(changed.value("uid"), QJsonValue(qint64{12884901929}));
      QCOMPARE(changed.value("name"), QJsonValue("Updated"));
      QCOMPARE(changed.value("color"), QJsonValue("#112233"));
      QCOMPARE(changed.value("public"), QJsonValue(false));
      const QByteArray clear = R"({"jsonrpc":"2.0","id":3,"method":"tags_set","params":{"uid":12884901931}})";
      const auto cleared = rpc(clear).value("result").toObject();
      QCOMPARE(cleared.value("group"), QJsonValue(QJsonValue::Null));
      QCOMPARE(cleared.value("color"), tag.value("color"));
      const auto saved = core::Document::parse(test::read(tagsPath).toStdString());
      QVERIFY(saved && saved->find("3") && saved->find("3")->find("41") && saved->find("3")->find("43"));
      const auto* config = saved->find("3")->find("41")->find("c");
      QVERIFY(config && config->find("future") && config->find("future")->bytes == "opaque");
      const auto listed = rpc(R"({"method":"tags-get-list","arguments":{"fields":["name"]}})");
      const QJsonArray rows{QJsonObject{{"name", "Updated"}}, QJsonObject{{"name", QStringLiteral("New β")}}};
      QCOMPARE(listed.value("arguments").toObject().value("tags"), QJsonValue(rows));
      const auto enabled = rpc(enableConstraint).value("result").toObject();
      const QJsonObject active{{"text", "isPrivate()"}, {"mode", "am=1;"}, {"enabled", true}};
      QCOMPARE(enabled.value("constraint"), QJsonValue(active));
      QCOMPARE(enabled.value("auto_add"), QJsonValue(true));
      QCOMPARE(enabled.value("auto_remove"), QJsonValue(false));
      QCOMPARE(enabled.value("public"), QJsonValue(false));
      const auto policy = rpc(policyFields).value("result").toObject().value("tags").toArray();
      const QJsonObject automatedTag{{"name", QStringLiteral("New β")}, {"canBePublic", false}, {"public", false},
          {"auto_add", true}, {"auto_remove", false}};
      QVERIFY(policy.contains(automatedTag));
      const auto constraints = rpc(R"({"method":"tags-get-list","arguments":{"fields":["constraint"]}})").value("arguments").toObject();
      QCOMPARE(constraints.value("tags"), QJsonValue(QJsonArray{QJsonObject{}, QJsonObject{{"constraint", active}}}));
      QCOMPARE(constraints.value("tags-hc"), QJsonValue("fffffffff4a715dd"));
      const auto unchanged = rpc(
          R"({"jsonrpc":"2.0","id":5,"method":"tags_get_list","params":{"fields":["constraint"],"tags-hc":"fffffffff4a715dd"}})");
      QCOMPARE(unchanged.value("result"), QJsonValue(QJsonObject{{"tags-hc", "fffffffff4a715dd"}}));
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
  }

  void addMetainfoThroughTheOwnedProfile_data() {
    QTest::addColumn<bool>("viewOnly");
    QTest::addColumn<bool>("categoryOnly");
    QTest::addColumn<bool>("disabledTags");
    QTest::addColumn<bool>("backupArchive");
    QTest::newRow("full") << false << false << false << false;
    QTest::newRow("category-only") << false << true << false << false;
    QTest::newRow("disabled-stale") << false << true << true << false;
    QTest::newRow("backup-archive") << false << false << false << true;
    QTest::newRow("view") << true << false << false << false;
  }

  void addMetainfoThroughTheOwnedProfile() {
    QFETCH(bool, viewOnly);
    QFETCH(bool, categoryOnly);
    QFETCH(bool, disabledTags);
    QFETCH(bool, backupArchive);
    existing_controls_fixture::Profile profile(false, false, false);
    test::OwnedEngineFixture multi(true), single(false);
    const auto meta = [](const auto& fixture) {
      const auto source = core::Document::parse(test::read(fixture.stateFile).toStdString());
      test::require(source && source->find("info"), "Find the generated original info dictionary");
      const auto info = core::encodeValue(*source->find("info"));
      test::require(info.has_value(), "Read the generated original info dictionary");
      return QString::fromLatin1(QByteArray::fromStdString("d4:info" + *info + "e").toBase64());
    };
    const auto destination = profile.root.filePath(QStringLiteral("rpc-downloads"));
    QVERIFY(QDir().mkpath(destination));
    const auto settingsPath = profile.path + "/biglybt.config";
    auto settings = core::Document::parse(test::read(settingsPath).toStdString());
    // Preseed the reminder so its asynchronous first-add write cannot race the session-set snapshot.
    QVERIFY(settings && settings->replaceValue("TCP.Listen.Port.Enable", "i1e") &&
        settings->replaceValue("donations.nextAskHours", "i48e") &&
        settings->replaceValue("Default Start Torrents Stopped Auto Pause", "i1e") &&
        settings->replaceValue("Default save path", existing_controls_fixture::b(destination.toUtf8().toStdString())));
    QVERIFY(settings->replaceValue("locale", "5:de_DE"));
    if (disabledTags) { QVERIFY(settings->replaceValue("tagmanager.enable", "i0e")); }
    if (backupArchive) { test::write(profile.path + "/dlarchive.config.bak", "de"); }
    setListenerFields(*settings, reserveRpcPort(), viewOnly);
    test::write(settingsPath, QByteArray::fromStdString(settings->serialize()));
    const auto inventoryPath = profile.path + QStringLiteral("/downloads.config");
    const auto before = test::read(inventoryPath);

    QVERIFY(multi.hash);
    const auto tagsPath = profile.path + "/tag.config";
    const auto oldTag = core::editSavedDownloadTags("de", core::SavedTagCreate{"tag.type.ds.stop", {}});
    QVERIFY(oldTag && oldTag->createdId);
    const auto stale = core::editSavedDownloadTags(oldTag->value.source->originalBytes(),
        core::SavedTagAddMember{*oldTag->createdId, *multi.hash, 123});
    QVERIFY(stale && stale->changed);
    test::write(tagsPath, QByteArray::fromStdString(stale->value.source->originalBytes()));
    app::SessionBridge bridge;
    QSignalSpy statistics(&bridge, &app::SessionBridge::manualTagStatisticsReady);
    QSignalSpy ready(&bridge, &app::SessionBridge::snapshotReady), endpoints(&bridge, &app::SessionBridge::localRpcReady),
        closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(profile.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !ready.isEmpty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc(viewOnly ? "generated-xmwebui" : "xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && endpoints.size() == 1, 10000);
    const auto port = static_cast<quint16>(endpoints.last().at(1).toUInt());
    QVERIFY(port);
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) + "\r\n" +
          basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto rpc = [&](const QJsonObject& call) {
      const auto wire = request(QJsonDocument(call).toJson(QJsonDocument::Compact), session);
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    QJsonObject arguments{{"vuze_tags", QJsonArray{" tag.type.ds.stop ", "Two", "Angehalten", "Stopped", "Two", " "}},
        {"vuze_category", "  Books  "}, {"metainfo", meta(multi)}, {"paused", true}, {"download-dir", destination},
        {"files-unwanted", QJsonArray{1}}, {"priority-high", QJsonArray{0}}, {"sequential", true}};
    if (categoryOnly) { arguments.remove("vuze_tags"); }
    const QJsonObject legacy{{"method", "torrent-add"}, {"arguments", arguments}};
    const QJsonObject modern{{"jsonrpc", "2.0"}, {"id", 17}, {"method", "torrent_add"}, {"params", arguments}};
    const auto features = rpc(QJsonObject{{"method", "session-get"}, {"arguments", QJsonObject{{"fields", QJsonArray{"rpc-supports"}}}}})
        .value("arguments").toObject().value("rpc-supports").toArray();
    const auto modernFeatures = rpc(QJsonObject{{"jsonrpc", "2.0"}, {"id", 16}, {"method", "session_get"},
        {"params", QJsonObject{{"fields", QJsonArray{"rpc_supports"}}}}}).value("result").toObject().value("rpc_supports").toArray();
    QCOMPARE(modernFeatures, features);
    QVERIFY(features.contains(QJsonValue("method:vuze-search-start")) && features.contains(QJsonValue("method:subscription-get")));
    QCOMPARE(features.contains(QJsonValue("method:tags-set")), !viewOnly);
    QCOMPARE(features.contains(QJsonValue("torrent-add:torrent-duplicate")), !viewOnly);
    const QString startPreference = QStringLiteral("Default Start Torrents Stopped");
    const QString pausePreference = QStringLiteral("Default Start Torrents Stopped Auto Pause");
    const QJsonObject requestedPreferences{{"parameters", QJsonArray{startPreference, pausePreference, "Plugin.xmwebui.Password"}},
        {"sections", QJsonArray{"files", "torrents"}}};
    const auto typed = rpc(QJsonObject{{"method", "config-get"}, {"arguments", requestedPreferences}}).value("arguments").toObject();
    QCOMPARE(rpc(QJsonObject{{"jsonrpc", "2.0"}, {"id", 20}, {"method", "config_get"}, {"params", requestedPreferences}}).value("result"), QJsonValue(typed));
    const auto parameters = typed.value("parameters").toObject();
    QCOMPARE(parameters.size(), 2);
    QCOMPARE(parameters.value(startPreference).toObject().value("type"), QJsonValue("Boolean"));
    QCOMPARE(parameters.value(startPreference).toObject().value("val"), QJsonValue(false));
    QCOMPARE(parameters.value(pausePreference).toObject().value("val"), QJsonValue(true));
    QCOMPARE(typed.value("sections").toObject().value("torrents").toObject().value("parameters").toArray().size(), 2);
    const QJsonObject resetPreferences{{"parameters", QJsonObject{{startPreference, QJsonValue(QJsonValue::Null)},
        {pausePreference, "invalid"}, {"Plugin.xmwebui.Password", "disabled"}}}, {"section_id", "torrents"}};
    const QJsonObject reset{{"jsonrpc", "2.0"}, {"id", 21}, {"method", "config_set"}, {"params", resetPreferences}};
    const auto legacyDestination = destination + "/legacy-default";
    const QJsonObject legacyDirectory{{"method", "session-set"}, {"arguments", QJsonObject{{"download-dir", legacyDestination}}}};
    if (viewOnly) {
      for (const auto& call : {legacy, modern, reset, legacyDirectory}) {
        QVERIFY(request(QJsonDocument(call).toJson(QJsonDocument::Compact), session).startsWith("HTTP/1.1 403 "));
      }
      QCOMPARE(test::read(inventoryPath), before);
    } else {
      const auto invalid = rpc(QJsonObject{{"method", "torrent-add"}, {"arguments", QJsonObject{{"metainfo", "invalid ?"}}}});
      QVERIFY(invalid.value("result").toString().contains("base64"));
      QCOMPARE(test::read(inventoryPath), before);
      auto reserved = arguments;
      reserved.insert("vuze_category", "__all__");
      QVERIFY(rpc(QJsonObject{{"method", "torrent-add"}, {"arguments", reserved}}).value("result").toString().contains("category"));
      QCOMPARE(test::read(inventoryPath), before);
      reserved = arguments;
      reserved.insert("vuze_tags", QJsonArray{"valid", false});
      QVERIFY(rpc(QJsonObject{{"method", "torrent-add"}, {"arguments", reserved}}).value("result").toString().contains("tag"));
      QCOMPARE(test::read(inventoryPath), before);
      reserved.insert("vuze_tags", QJsonArray{"Books\n2026"});
      QVERIFY(rpc(QJsonObject{{"method", "torrent-add"}, {"arguments", reserved}}).value("result").toString().contains("tag"));
      QCOMPARE(test::read(inventoryPath), before);
      QCOMPARE(test::read(tagsPath), QByteArray::fromStdString(stale->value.source->originalBytes()));
      if (!disabledTags && !backupArchive) {
        auto malformed = arguments;
        auto metainfo = QByteArray::fromBase64(meta(multi).toLatin1());
        metainfo.insert(1, "10:attributesd8:categoryi1ee");
        malformed.insert("metainfo", QString::fromLatin1(metainfo.toBase64()));
        const auto invalidCategory = rpc(QJsonObject{{"method", "torrent-add"}, {"arguments", malformed}});
        QVERIFY(invalidCategory.value("result").toString().contains("category"));
        QCOMPARE(test::read(inventoryPath), before);
        const auto hold = profile.path + "/BiglyBTC.rpc-intake." + QString::fromStdString(multi.hash->hex()) + ".config";
        for (const auto& id : {QByteArray("3:bad"), QByteArray("i7e")}) {
          auto original = QByteArray::fromBase64(meta(multi).toLatin1());
          original.insert(1, "10:attributesd25:Plugin.xmwebui.xmui.dl.id" + id + "e");
          malformed.insert("metainfo", QString::fromLatin1(original.toBase64()));
          const auto invalidId = rpc(QJsonObject{{"method", "torrent-add"}, {"arguments", malformed}});
          QVERIFY2(invalidId.value("result").toString().contains("RPC ID"), QJsonDocument(invalidId).toJson().constData());
          QCOMPARE(test::read(inventoryPath), before);
          QVERIFY(!QFileInfo::exists(hold));
        }
        auto flagged = QByteArray::fromBase64(meta(multi).toLatin1());
        flagged.insert(1, "10:attributesd5:flagsi512ee");
        malformed.insert("metainfo", QString::fromLatin1(flagged.toBase64()));
        const auto invalidMode = rpc(QJsonObject{{"method", "torrent-add"}, {"arguments", malformed}});
        QVERIFY(invalidMode.value("result").toString().contains("metadata-only"));
        QCOMPARE(test::read(inventoryPath), before);
        QVERIFY(!QFileInfo::exists(hold));
        auto relative = arguments;
        relative.insert("download-dir", "relative");
        const auto rejected = rpc(QJsonObject{{"method", "torrent-add"}, {"arguments", relative}});
        QVERIFY(rejected.value("result") != QJsonValue("success"));
        QCOMPARE(test::read(inventoryPath), before);
        QVERIFY(!QFileInfo::exists(hold));
        const auto cacheSaving = profile.path + "/active/cache.dat.bak.saving";
        test::write(cacheSaving, "pending");
        const auto blockedCache = rpc(legacy);
        QVERIFY(blockedCache.value("result").toString().contains("recovery"));
        QCOMPARE(test::read(inventoryPath), before);
        QCOMPARE(test::read(tagsPath), QByteArray::fromStdString(stale->value.source->originalBytes()));
        QVERIFY(!QFileInfo::exists(profile.path + "/categories.config"));
        QVERIFY(QFile::remove(cacheSaving));
        const auto key = QByteArray::fromStdString(multi.hash->hex());
        test::write(hold + ".saving", "d4:hash" + QByteArray::number(key.size()) + ":" + key + "e");
      }
      const auto first = rpc(legacy);
      if (disabledTags || backupArchive) {
        QVERIFY2(first.value("result").toString().contains(disabledTags ? "tag" : "recovery"),
            QJsonDocument(first).toJson(QJsonDocument::Compact).constData());
        QCOMPARE(test::read(inventoryPath), before);
        QCOMPARE(test::read(tagsPath), QByteArray::fromStdString(stale->value.source->originalBytes()));
        QVERIFY(!QFileInfo::exists(profile.path + "/categories.config"));
        QVERIFY(bridge.closeSession());
        QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
        return;
      }
      QVERIFY2(first.value("result") == QJsonValue("success"), QJsonDocument(first).toJson(QJsonDocument::Compact).constData());
      const auto added = first.value("arguments").toObject().value("torrent-added").toObject();
      const auto id = added.value("id").toInteger(-1);
      QVERIFY(id > 0);
      QVERIFY2(!added.contains("warning"), QJsonDocument(first).toJson(QJsonDocument::Compact).constData());
      QCOMPARE(added.value("name"), QJsonValue("bundle"));
      QVERIFY(multi.hash);
      const auto hash = QString::fromStdString(multi.hash->hex());
      QCOMPARE(added.value("hashString"), QJsonValue(hash));
      const auto after = test::read(inventoryPath);
      QVERIFY(!QFileInfo::exists(profile.path + "/BiglyBTC.rpc-intake." + hash + ".config"));
      QVERIFY(!QFileInfo::exists(profile.path + "/BiglyBTC.rpc-intake." + hash + ".config.saving"));
      const auto definitions = test::read(profile.path + "/categories.config");
      QVERIFY(definitions.contains("Books"));
      const auto initialTags = test::read(tagsPath);
      const auto savedTags = core::readSavedDownloadTags(initialTags.toStdString());
      if (categoryOnly) {
        QVERIFY(savedTags && savedTags->tags.size() == 1 && savedTags->tags.front().uniqueHashes.empty());
        const auto state = core::Document::parse(test::read(profile.path + "/active/" + hash + ".dat").toStdString());
        QVERIFY(state && state->find("attributes") && state->find("attributes")->find("category") &&
            state->find("attributes")->find("category")->bytes == "Books");
        QVERIFY(bridge.closeSession());
        QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
        return;
      }
      QVERIFY(savedTags && savedTags->tags.size() == 2 && !initialTags.contains("Discovery"));
      const auto* manual = savedTags->source->find("3");
      const auto* refreshed = manual ? manual->find("1") : nullptr;
      const auto* properties = refreshed ? refreshed->find("p") : nullptr;
      QVERIFY(properties && properties->children.size() == 1 && properties->children.front().find("a") &&
          properties->children.front().find("a")->integer > 123);
      for (const auto& tag : savedTags->tags) {
        QVERIFY(tag.rawName == "tag.type.ds.stop" || tag.rawName == "Two");
        QVERIFY(tag.uniqueHashes.size() == 1 && tag.uniqueHashes.front() == *multi.hash);
      }
      const auto tagStatisticsReady = [&] {
        if (statistics.isEmpty() || ready.isEmpty()) { return false; }
        const auto packet = qvariant_cast<ui::ManualTagStatisticsPresentation>(statistics.last().front());
        const auto library = qvariant_cast<ui::Presentation>(ready.last().front());
        return packet && library && packet->libraryRevision == library->revision && packet->membership &&
            packet->membership->rows().size() == 2 && std::ranges::all_of(packet->membership->rows(), [&](const auto& row) {
              return !row.unresolvedCount && row.resolvedCount == 1 && row.resolvedHashes.front() == *multi.hash;
            });
      };
      QTRY_VERIFY_WITH_TIMEOUT(tagStatisticsReady(), 5000);
      auto other = arguments;
      other.insert("vuze_category", "Other");
      other.insert("vuze_tags", QJsonArray{"Other"});
      auto duplicate = modern;
      duplicate.insert("params", other);
      const auto requestAgain = rpc(duplicate);
      QCOMPARE(test::read(tagsPath), initialTags);
      QCOMPARE(test::read(profile.path + "/categories.config"), definitions);
      const auto receipt = requestAgain.value("result").toObject().value("torrent_duplicate").toObject();
      QCOMPARE(receipt.value("id"), QJsonValue(id));
      QCOMPARE(receipt.value("hash_string"), QJsonValue(hash));
      QCOMPARE(test::read(inventoryPath), after);
      const auto document = core::Document::parse(after.toStdString());
      QVERIFY(document && document->find("downloads"));
      const auto savedLibrary = core::readLibrary(*document);
      QVERIFY(savedLibrary && std::ranges::any_of(savedLibrary->paused,
          [&](const auto& pause) { return pause.hash == *multi.hash && !pause.forceStart; }));
      const auto& downloads = document->find("downloads")->children;
      QCOMPARE(downloads.size(), 2u);
      const auto stored = std::ranges::find_if(downloads, [](const auto& row) {
        const auto* name = row.find("save_file");
        return name && name->bytes.ends_with("bundle");
      });
      QVERIFY(stored != downloads.end() && stored->find("state") && stored->find("state")->integer == 70);
      const auto policies = compat::originalFilePolicy(*stored, 2);
      QVERIFY(policies && policies->size() == 2);
      QVERIFY(!policies->front().skipped && policies->front().priority == 1 && policies->back().skipped);
      const auto state = core::Document::parse(test::read(profile.path + "/active/" + hash + ".dat").toStdString());
      QVERIFY(state && state->find("attributes"));
      const auto* flags = state->find("attributes")->find("flags");
      QVERIFY(flags && (flags->integer & 0x2000) != 0);
      const auto* category = state->find("attributes")->find("category");
      QVERIFY(category && category->bytes == "Books");
      QVERIFY(!QFileInfo::exists(destination + "/bundle"));

      const QJsonObject secondCall{{"jsonrpc", "2.0"}, {"id", 18}, {"method", "torrent_add"}, {"params", QJsonObject{
          {"metainfo", meta(single)}, {"vuze_category", "Books"}, {"vuze_tags", QJsonArray{"tag.type.ds.stop", "Three"}}}}};
      const auto secondReply = rpc(secondCall);
      const auto second = secondReply.value("result").toObject().value("torrent_added").toObject();
      QVERIFY2(second.value("id").toInteger(-1) > id, QJsonDocument(secondReply).toJson(QJsonDocument::Compact).constData());
      QVERIFY2(!second.contains("warning"), QJsonDocument(secondReply).toJson(QJsonDocument::Compact).constData());
      QVERIFY(single.hash);
      const auto startedHash = QString::fromStdString(single.hash->hex());
      QCOMPARE(test::read(profile.path + "/categories.config"), definitions);
      const auto updatedTags = core::readSavedDownloadTags(test::read(tagsPath).toStdString());
      QVERIFY(updatedTags && updatedTags->tags.size() == 3);
      for (const auto& tag : updatedTags->tags) {
        QVERIFY(tag.id && tag.rawName);
        QCOMPARE(*tag.id, *tag.rawName == "tag.type.ds.stop" ? 1 : *tag.rawName == "Two" ? 3 : 4);
        QCOMPARE(std::ranges::contains(tag.uniqueHashes, *single.hash), *tag.rawName != "Two");
        QCOMPARE(std::ranges::contains(tag.uniqueHashes, *multi.hash), *tag.rawName != "Three");
      }
      const auto started = core::Document::parse(test::read(profile.path + "/active/" + startedHash + ".dat").toStdString());
      QVERIFY(started && started->find("attributes") && started->find("attributes")->find("category") &&
          started->find("attributes")->find("category")->bytes == "Books");
      const auto admitted = [&] {
        const auto current = qvariant_cast<ui::Presentation>(ready.last().front());
        if (!current) { return false; }
        const auto item = std::ranges::find(current->items, startedHash, &ui::LibraryItem::hash);
        return item != current->items.end() && item->providerAdmission != 0;
      };
      QTRY_VERIFY_WITH_TIMEOUT(admitted(), 10000);

      const auto heldPath = profile.path + "/BiglyBTC.rpc-intake." + hash + ".config";
      test::write(heldPath, "d4:hash40:" + hash.toLatin1() + "e");
      const QJsonObject selection{{"ids", QJsonArray{id, second.value("id")}}};
      for (const auto* method : {"torrent-start", "torrent-start-now"}) {
        const auto refused = rpc(QJsonObject{{"method", method}, {"arguments", selection}});
        QVERIFY2(refused.value("result").toString().contains("individually"), QJsonDocument(refused).toJson().constData());
        QVERIFY(QFileInfo::exists(heldPath));
      }
      QVERIFY(QFile::remove(heldPath));

      const auto settingsBefore = test::read(settingsPath);
      const QJsonObject relativePreferences{{"download-dir", "relative"}, {"start-added-torrents", false}};
      const auto invalidPath = rpc(QJsonObject{{"method", "session-set"}, {"arguments", relativePreferences}});
      QVERIFY(invalidPath.value("result").toString().contains("absolute path"));
      QCOMPARE(test::read(settingsPath), settingsBefore);
      QCOMPARE(rpc(legacyDirectory).value("result"), QJsonValue("success"));
      const QJsonObject legacyQuery{{"fields", QJsonArray{"download-dir"}}};
      QCOMPARE(rpc(QJsonObject{{"method", "session-get"}, {"arguments", legacyQuery}}).value("arguments").toObject().value("download-dir"),
          QJsonValue(legacyDestination));
      const auto nextDestination = destination + "/next-default";
      QVERIFY(QDir().mkpath(nextDestination));
      const QJsonObject modernPreferences{{"download_dir", nextDestination}, {"start_added_torrents", false}};
      const auto prefs = rpc(QJsonObject{{"jsonrpc", "2.0"}, {"id", 31}, {"method", "session_set"}, {"params", modernPreferences}});
      QCOMPARE(prefs.value("result"), QJsonValue(QJsonObject{}));
      test::OwnedEngineFixture third(false, false, QByteArray(16384, 'f'), 0, false, {}, {}, QStringLiteral("default-stopped.bin"));
      const QJsonObject thirdCall{{"method", "torrent-add"}, {"arguments", QJsonObject{{"metainfo", meta(third)}}}};
      const auto beforeRecovery = test::read(inventoryPath);
      const auto saving = tagsPath + ".saving";
      test::write(saving, initialTags);
      const auto blocked = rpc(QJsonObject{{"method", "torrent-add"}, {"arguments",
          QJsonObject{{"metainfo", meta(third)}, {"vuze_tags", QJsonArray{"Two"}}}}});
      QVERIFY2(blocked.value("result").toString().contains("tag"), QJsonDocument(blocked).toJson(QJsonDocument::Compact).constData());
      QCOMPARE(test::read(inventoryPath), beforeRecovery);
      QCOMPARE(test::read(saving), initialTags);
      QVERIFY(QFile::remove(saving));
      const auto thirdReply = rpc(thirdCall);
      const auto stoppedId = thirdReply.value("arguments").toObject().value("torrent-added").toObject().value("id").toInteger(-1);
      QVERIFY2(stoppedId > second.value("id").toInteger(), QJsonDocument(thirdReply).toJson(QJsonDocument::Compact).constData());
      const QJsonObject selected{{"ids", QJsonArray{stoppedId}}, {"fields", QJsonArray{"status", "downloadDir"}}};
      const auto stopped = rpc(QJsonObject{{"method", "torrent-get"}, {"arguments", selected}})
          .value("arguments").toObject().value("torrents").toArray();
      const QJsonArray stoppedRow{QJsonObject{{"status", 0}, {"status.biglybt", 70}, {"downloadDir", nextDestination}}};
      QCOMPARE(stopped, stoppedRow);
      const auto changes = rpc(reset).value("result").toObject();
      QCOMPARE(changes.value("error").toObject().size(), 2);
      const auto start = changes.value("success").toObject().value(startPreference).toObject();
      QCOMPARE(start.value("set"), QJsonValue(false));
      QCOMPARE(start.value("val"), QJsonValue(false));
      const auto restored = core::Document::parse(test::read(settingsPath).toStdString());
      QVERIFY(restored && !restored->find(startPreference.toStdString()) && restored->find(pausePreference.toStdString()));
      const auto* password = restored->find("Plugin.xmwebui.Password");
      QVERIFY(password && password->type == core::Node::Type::Bytes && password->bytes.size() == 20);
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
  }

  void rpcLifecycleUsesTheDesktopCloseHandshake_data() {
    QTest::addColumn<bool>("viewOnly");
    QTest::addColumn<bool>("restart");
    QTest::newRow("legacy-close") << false << false;
    QTest::newRow("modern-restart") << false << true;
    QTest::newRow("view") << true << false;
  }

  void rpcLifecycleUsesTheDesktopCloseHandshake() {
    QFETCH(bool, viewOnly);
    QFETCH(bool, restart);
    existing_controls_fixture::Profile profile(false, false, false);
    const auto settingsPath = profile.path + "/biglybt.config";
    auto settings = core::Document::parse(test::read(settingsPath).toStdString());
    QVERIFY(settings && settings->replaceValue("TCP.Listen.Port.Enable", "i1e"));
    setListenerFields(*settings, reserveRpcPort(), viewOnly);
    test::write(settingsPath, QByteArray::fromStdString(settings->serialize()));

    app::SessionBridge bridge;
    ui::LibraryWindow window;
    window.enableSessionCloseHandshake();
    connect(&bridge, &app::SessionBridge::columnLayoutSessionReady, &window, &ui::LibraryWindow::beginColumnLayoutSession);
    connect(&bridge, &app::SessionBridge::snapshotReady, &window, &ui::LibraryWindow::setPresentation);
    connect(&bridge, &app::SessionBridge::busyChanged, &window, &ui::LibraryWindow::setBusy);
    connect(&window, &ui::LibraryWindow::sessionCloseRequested, &bridge, [&] {
      if (!bridge.closeSession()) { window.retrySessionClose(); }
    });
    connect(&bridge, &app::SessionBridge::sessionClosed, &window, &ui::LibraryWindow::completeSessionClose);
    QSignalSpy ready(&bridge, &app::SessionBridge::snapshotReady), endpoints(&bridge, &app::SessionBridge::localRpcReady),
        asked(&bridge, &app::SessionBridge::localRpcLifecycleRequested), closed(&bridge, &app::SessionBridge::sessionClosed);
    bool allowClose = false, accepted = false;
    connect(&bridge, &app::SessionBridge::localRpcLifecycleRequested, &window, [&](quint64 session, bool) {
      accepted = allowClose && window.requestLocalRpcClose(session);
      if (!accepted) { bridge.rejectLocalRpcLifecycle(session); }
    });

    QVERIFY(bridge.openNormal(profile.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !ready.isEmpty(), 10000);
    window.show();
    QVERIFY(bridge.startSavedLocalRpc(viewOnly ? "generated-xmwebui" : "xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && endpoints.size() == 1, 10000);
    const auto port = static_cast<quint16>(endpoints.last().at(1).toUInt());
    QVERIFY(port);
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) + "\r\n" +
          basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto decoded = [](const QByteArray& wire) {
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    const QByteArray status = R"({"method":"vuze-lifecycle","arguments":{"cmd":"status"}})";
    const QByteArray close = R"({"method":"vuze-lifecycle","tag":7,"arguments":{"cmd":"close"}})";
    const QByteArray restartCall = R"({"jsonrpc":"2.0","id":8,"method":"vuze_lifecycle","params":{"cmd":"restart"}})";
    if (viewOnly) {
      for (const auto& call : {status, close, restartCall}) { QVERIFY(request(call, session).startsWith("HTTP/1.1 403 ")); }
      QVERIFY(asked.isEmpty() && closed.isEmpty());
      QVERIFY(bridge.closeSession());
    } else {
      const auto state = [&] { return decoded(request(status, session)).value("arguments").toObject().value("state").toInt(); };
      QCOMPARE(state(), 1);
      QCOMPARE(decoded(request(close, session)).value("result"), QJsonValue("success"));
      QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 1, 5000);
      QTRY_COMPARE_WITH_TIMEOUT(state(), 1, 5000);
      QVERIFY(!accepted && closed.isEmpty());
      allowClose = true;
      const auto reply = decoded(request(restart ? restartCall : close, session));
      if (restart) {
        QCOMPARE(reply.value("id"), QJsonValue(8));
        QCOMPARE(reply.value("result"), QJsonValue(QJsonObject{}));
      } else {
        QCOMPARE(reply.value("tag"), QJsonValue(7));
        QCOMPARE(reply.value("result"), QJsonValue("success"));
      }
      QTRY_COMPARE_WITH_TIMEOUT(asked.size(), 2, 5000);
      QCOMPARE(asked.last().at(1).toBool(), restart);
      QVERIFY(accepted);
    }
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
    QVERIFY(closed.last().at(1).toBool() && closed.last().at(2).toBool());
    QVERIFY(storage::ProfileLease::acquire(profile.path.toStdString()));
  }

  void reportEffectiveChokeAfterAllowedFast_data() {
    QTest::addColumn<int>("completed");
    QTest::addColumn<bool>("offerCompleted");
    QTest::addColumn<bool>("rejectWanted");
    QTest::newRow("ten-complete-pieces") << 10 << true << false;
    QTest::newRow("eleven-complete-pieces") << 11 << true << false;
    QTest::newRow("reject-sole-grant") << 10 << false << true;
    QTest::newRow("reject-one-of-two-grants") << 10 << true << true;
  }

  void reportEffectiveChokeAfterAllowedFast() {
#ifndef BIGLYBTC_BOUNDED_PEER_INFO_SDK
    QSKIP("The selected SDK does not expose bounded peer information");
#else
    QFETCH(int, completed);
    QFETCH(bool, offerCompleted);
    QFETCH(bool, rejectWanted);
    constexpr int PieceBytes = 16384;
    QByteArray payload((completed + 1) * PieceBytes, '\0');
    for (qsizetype i = 0; i < payload.size(); ++i) { payload[i] = static_cast<char>((i + i / 251) % 251); }
    test::OwnedEngineFixture fixture(false, false, payload, 0, false, completed);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 10000);

    QTcpSocket connection;
    connection.setProxy(QNetworkProxy::NoProxy);
    connection.connectToHost(QHostAddress::LocalHost, fixture.port());
    QTRY_COMPARE_WITH_TIMEOUT(connection.state(), QAbstractSocket::ConnectedState, 5000);

    const auto hash = fixture.hash->bytes();
    QByteArray handshake(1, char(19));
    handshake += "BitTorrent protocol";
    handshake += QByteArray::fromHex("0000000000000004"); // Fast Extension
    handshake.append(reinterpret_cast<const char*>(hash.data()), static_cast<qsizetype>(hash.size()));
    handshake += "-TC0001-AllowFastABC";
    QCOMPARE(handshake.size(), 68);
    QByteArray bitfield = QByteArray::fromHex("00000003050000");
    bitfield[5 + completed / 8] = char(0x80 >> (completed % 8));
    const auto availability = handshake + bitfield;
    QCOMPARE(connection.write(availability), availability.size());

    const auto remoteChoke = [&]() -> std::optional<bool> {
      const auto flags = fixture.boundedPeerFlags();
      if (!flags || bool(*flags & (libtorrent::peer_info::connecting | libtorrent::peer_info::handshake)) ||
          !bool(*flags & libtorrent::peer_info::interesting)) { return std::nullopt; }
      return bool(*flags & libtorrent::peer_info::remote_choked);
    };
    const auto sawInterest = [&] {
      const auto flags = fixture.boundedPeerFlags();
      return flags && bool(*flags & libtorrent::peer_info::remote_interested);
    };
    QTRY_VERIFY_WITH_TIMEOUT(remoteChoke() == true, 5000);
    // Piece zero is valid and already local. The snapshot records the grant
    // even though the libtorrent picker has no reason to download it.
    if (offerCompleted) {
      const auto offers = QByteArray::fromHex("000000051100000000").repeated(128);
      QCOMPARE(connection.write(offers), offers.size());
      if (completed == 10) { QTRY_VERIFY_WITH_TIMEOUT(remoteChoke() == false, 5000); }
    }
    if (rejectWanted) {
      auto offer = QByteArray::fromHex("000000051100000000");
      qToBigEndian(static_cast<quint32>(completed), offer.data() + 5);
      QCOMPARE(connection.write(offer), offer.size());
      QByteArray incoming;
      QByteArray reject;
      bool receivedHandshake = false;
      const auto receivedRequest = [&] {
        incoming += connection.readAll();
        if (!receivedHandshake) {
          if (incoming.size() < 68) { return false; }
          incoming.remove(0, 68);
          receivedHandshake = true;
        }
        while (incoming.size() >= 4) {
          const auto size = qFromBigEndian<quint32>(incoming.constData());
          if (size > 65536 || incoming.size() < static_cast<qsizetype>(size) + 4) { return false; }
          if (size == 13 && incoming.at(4) == 6 &&
              qFromBigEndian<quint32>(incoming.constData() + 5) == static_cast<quint32>(completed)) {
            reject = incoming.first(17);
            reject[4] = 16; // Reject Request
            return true;
          }
          incoming.remove(0, static_cast<qsizetype>(size) + 4);
        }
        return false;
      };
      QTRY_VERIFY_WITH_TIMEOUT(receivedRequest(), 5000);
      QTRY_VERIFY_WITH_TIMEOUT(remoteChoke() == false, 5000);
      const auto processed = reject + QByteArray::fromHex("0000000102"); // Interested
      QCOMPARE(connection.write(processed), processed.size());
      QTRY_VERIFY_WITH_TIMEOUT(sawInterest(), 5000);
      QVERIFY(remoteChoke() == !offerCompleted);
      return;
    }
    const auto unchoke = QByteArray::fromHex("0000000101");
    QCOMPARE(connection.write(unchoke), unchoke.size());
    QTRY_VERIFY_WITH_TIMEOUT(remoteChoke() == false, 5000);
    const auto chokeAndInterest = QByteArray::fromHex("00000001000000000102");
    QCOMPARE(connection.write(chokeAndInterest), chokeAndInterest.size());
    QTRY_VERIFY_WITH_TIMEOUT(sawInterest(), 5000);
    QVERIFY(remoteChoke() == (completed > 10));
    QByteArray haves;
    for (int index = 0; index < completed; ++index) {
      auto have = QByteArray::fromHex("000000050400000000");
      qToBigEndian(static_cast<quint32>(index), have.data() + 5);
      haves += have;
    }
    QCOMPARE(connection.write(haves), haves.size());
    QTRY_VERIFY_WITH_TIMEOUT(!sawInterest() && remoteChoke().has_value(), 5000);
#endif
  }

  void reportDesiredAvailableWithWithheldWantedPiece() {
    QByteArray payload(test::OwnedEngineFixture::PayloadBytes - 8191, '\0');
    for (qsizetype index = 0; index < payload.size(); ++index) {
      payload[index] = static_cast<char>((index * 31 + 17) % 251);
    }
    test::OwnedEngineFixture fixture(false, false, payload, 0, false, 0);
    saveId(fixture, 37);
    constexpr qint64 PieceBytes = 16384;
    const auto inventoryPath = fixture.profile + QStringLiteral("/downloads.config");
    auto inventory = core::Document::parse(test::read(inventoryPath).toStdString());
    const auto* entries = inventory ? inventory->find("downloads") : nullptr;
    QVERIFY(entries && entries->children.size() == 1);
    auto download = core::Document::parse(core::encodeValue(entries->children.front()).value());
    QVERIFY(download && download->replaceValue("state", "i70e") && download->replaceValue("maxdl", "i16384e") &&
        inventory->replaceValue("downloads", "l" + download->serialize() + "e"));
    test::write(inventoryPath, QByteArray::fromStdString(inventory->serialize()));

    const auto configuredPort = saveListener(fixture, false);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 10000);
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.empty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const auto port = static_cast<quint16>(listening.last().at(1).toUInt());
    QCOMPARE(int(port), configuredPort);
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) + "\r\n" +
          basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port, request({})));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto send = [&](const QByteArray& json) {
      const auto response = exchange(port, request(json, session));
      return QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto sample = [&] {
      const auto result = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["desiredAvailable","haveValid"]}})");
      const auto records = result.value("arguments").toObject().value("torrents").toArray();
      return records.size() == 1 ? records.first().toObject() : QJsonObject{};
    };
    QCOMPARE(send(R"({"method":"torrent-start","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    const auto seesOtherWantedPieces = [&] {
      const auto current = sample();
      const auto available = current.value("desiredAvailable").toInteger(-1);
      const auto verified = current.value("haveValid").toInteger(-1);
      return available > 0 && verified >= 0 && available + verified == payload.size() - PieceBytes;
    };
    QTRY_VERIFY_WITH_TIMEOUT(seesOtherWantedPieces(), 7000);
#ifdef BIGLYBTC_BOUNDED_PEER_INFO_SDK
    const auto progress = [&] {
      const auto reply = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["peers"],"peer-fields":["progress"]}})");
      const auto torrents = reply.value("arguments").toObject().value("torrents").toArray();
      const auto peers = torrents.isEmpty() ? QJsonArray{} : torrents.first().toObject().value("peers").toArray();
      return peers.size() == 1 ? peers.first().toObject().value("progress").toDouble(-1) : -1.0;
    };
    const auto thousandths = (payload.size() - PieceBytes) * 1000 / payload.size();
    QTRY_COMPARE_WITH_TIMEOUT(progress(), thousandths / 1000.0, 4000);
#endif
    const QJsonObject withheld{{"desiredAvailable", 0}, {"haveValid", payload.size() - PieceBytes}};
    QTRY_COMPARE_WITH_TIMEOUT(sample(), withheld, 14000);
    fixture.releaseDelayedPiece();
    const QJsonObject complete{{"desiredAvailable", 0}, {"haveValid", payload.size()}};
    QTRY_COMPARE_WITH_TIMEOUT(sample(), complete, 10000);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 12000);
  }

  void reannounceUsesAuthoritativeNoiseFlags() {
    test::OwnedEngineFixture fixture(false);
    saveId(fixture, 37);
    const auto writeFlags = [&](std::string_view value) {
      auto state = core::Document::parse(test::read(fixture.stateFile).toStdString());
      const auto* attributes = state ? state->find("attributes") : nullptr;
      test::require(attributes, "Read generated flags from the primary torrent state");
      auto fields = core::Document::parse(core::encodeValue(*attributes).value());
      test::require(fields && fields->replaceValue("flags", std::string(value)) &&
          state->replaceValue("attributes", fields->serialize()), "Save the generated flags");
      test::write(fixture.stateFile, QByteArray::fromStdString(state->serialize()));
    };
    const auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease);
    writeFlags("4:text");
    const auto primary = storage::readRpcProfileSnapshot(*lease, "xmwebui");
    QVERIFY(primary && primary->identities.size() == 1 && primary->hideLowNoise &&
        !primary->identities.front().lowNoise && primary->primaryStateLoads == 1);
    saveCachedIdentity(fixture, fixture.profile + "/active/cache.dat", false);
    writeFlags("i0e");
    const auto cached = storage::readRpcProfileSnapshot(*lease, "xmwebui");
    QVERIFY(cached && cached->identities.size() == 1 && cached->hideLowNoise &&
        !cached->identities.front().lowNoise && cached->primaryStateLoads == 0);
  }

  void lanTrackerReportsMatchedPeersInBothFormats_data() {
    QTest::addColumn<bool>("pluginAllowed");
    QTest::newRow("public") << true;
    QTest::newRow("plugin-source-disabled") << false;
  }

  void lanTrackerReportsMatchedPeersInBothFormats() {
    QFETCH(bool, pluginAllowed);
    using namespace biglybtc::lan;
    const QHostAddress local(QStringLiteral("127.0.0.1"));
    const QHostAddress remote(QStringLiteral("127.0.0.2"));
    QUdpSocket lan;
    lan.setProxy(QNetworkProxy::NoProxy);
    QVERIFY(lan.bind(remote, 16680, QAbstractSocket::DontShareAddress));
    QTcpServer peer;
    peer.setProxy(QNetworkProxy::NoProxy);
    QVERIFY(peer.listen(remote, 0));
    const Instance discovered{"original-lan-peer", "BiglyBT", remote, remote, peer.serverPort(), 0, 0};

    existing_controls_fixture::Profile fixture(true, false, false);
    auto metadata = core::Document::parse(test::read(fixture.state).toStdString());
    QVERIFY(metadata);
    auto attributes = core::Document::parse(core::encodeValue(*metadata->find("attributes")).value());
    QVERIFY(attributes && attributes->replaceValue("Plugin.xmwebui.xmui.dl.id", "i37e"));
    QVERIFY(metadata->replaceValue("attributes", attributes->serialize()));
    libtorrent::entry resume;
    resume["data"]["valid"] = 1;
    resume["data"]["blocks"] = libtorrent::entry::dictionary_type{};
    std::string present(fixture.original.size() / 16384, '\1');
    present.front() = '\0';
    resume["data"]["resume data"] = present;
    QVERIFY(metadata->replaceValue("resume", test::encoded(resume)));
    test::write(fixture.state, QByteArray::fromStdString(metadata->serialize()));

    const auto settingsPath = fixture.path + "/biglybt.config";
    auto settings = core::Document::parse(test::read(settingsPath).toStdString());
    QVERIFY(settings && settings->replaceValue("TCP.Listen.Port.Enable", "i1e") &&
        settings->replaceValue("Plugin.azlocaltracker.Plugin.localtracker.autoadd", "9:127.0.0.2") &&
        settings->replaceValue("Peer Source Selection Default.Plugin", pluginAllowed ? "i1e" : "i0e"));
    setListenerFields(*settings, reserveRpcPort(), false);
    test::write(settingsPath, QByteArray::fromStdString(settings->serialize()));

    const auto originalHash = fixture.hash.bytes();
    const auto lookup = QCryptographicHash::hash(
        QByteArrayView(reinterpret_cast<const char*>(originalHash.data()), originalHash.size()),
        QCryptographicHash::Sha1).toStdString();
    int requests = 0;
    connect(&lan, &QUdpSocket::readyRead, &lan, [&] {
      while (lan.hasPendingDatagrams()) {
        const auto packet = lan.receiveDatagram();
        const auto payload = packet.data();
        const auto message = decodeMessage(std::string_view(payload.constData(), payload.size()));
        if (!message || packet.senderAddress() != local) { continue; }
        std::optional<std::string> reply;
        if (message->kind == MessageKind::Search) {
          reply = encodeMessage({MessageKind::SearchReply, discovered, true,
              message->request, message->origin.id});
        } else if (message->kind == MessageKind::Track) {
          ++requests;
          if (message->subject != lookup || message->seed) { continue; }
          reply = encodeMessage({MessageKind::TrackReply, discovered, true,
              message->request, message->origin.id, true});
        }
        if (reply) {
          const auto size = static_cast<qint64>(reply->size());
          QCOMPARE(lan.writeDatagram(reply->data(), size, packet.senderAddress(), packet.senderPort()), size);
          if (message->kind == MessageKind::Track) {
            QCOMPARE(lan.writeDatagram(reply->data(), size, packet.senderAddress(), packet.senderPort()), size);
          }
        }
      }
    });

    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !snapshots.empty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_COMPARE_WITH_TIMEOUT(listening.size(), 1, 10000);
    const auto port = static_cast<quint16>(listening.first().at(1).toUInt());
    const auto credentials = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& body, const QByteArray& session = {}) {
      return exchange(port, "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + credentials + session + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    };
    const auto token = sessionId(request({}));
    QVERIFY(!token.isEmpty());
    const auto call = [&](const QByteArray& body) {
      const auto wire = request(body, "X-Transmission-Session-Id: " + token + "\r\n");
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto read = [&](bool rpc2) {
      const auto reply = call(rpc2
          ? R"({"jsonrpc":"2.0","id":72,"method":"torrent_get","params":{"ids":[37],"fields":["trackers","tracker_stats"]}})"
          : R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers","trackerStats"]}})");
      const auto rows = reply.value(rpc2 ? "result" : "arguments").toObject().value("torrents").toArray();
      return rows.isEmpty() ? QJsonObject{} : rows.first().toObject();
    };
    const auto lanRow = [](const QJsonArray& rows) {
      for (const auto& value : rows) {
        const auto row = value.toObject();
        if (row.value("id") == QJsonValue(LanTrackerId)) { return row; }
      }
      return QJsonObject{};
    };
    const auto check = [&](bool running, int seeds) {
      for (const bool rpc2 : {false, true}) {
        const auto torrent = read(rpc2);
        const auto row = lanRow(torrent.value(rpc2 ? "tracker_stats" : "trackerStats").toArray());
        const auto tracker = lanRow(torrent.value("trackers").toArray());
        QCOMPARE(row.value("host"), QJsonValue("LAN"));
        QCOMPARE(row.value("announce"), QJsonValue("1 local clients discovered"));
        QCOMPARE(tracker.value("announce"), row.value("announce"));
        QCOMPARE(tracker.value("scrape"), row.value("scrape"));
        QCOMPARE(row.value(rpc2 ? "announce_state" : "announceState"), QJsonValue(running ? 1 : 0));
        QCOMPARE(row.value(rpc2 ? "seeder_count" : "seederCount"), QJsonValue(seeds));
        QCOMPARE(row.value(rpc2 ? "leecher_count" : "leecherCount"), QJsonValue(running ? 0 : -1));
        QCOMPARE(row.value(rpc2 ? "last_announce_peer_count" : "lastAnnouncePeerCount"), QJsonValue(seeds));
        QCOMPARE(row.value(rpc2 ? "last_announce_time" : "lastAnnounceTime"), QJsonValue(0));
        const auto next = row.value(rpc2 ? "next_announce_time" : "nextAnnounceTime").toInteger(-1);
        if (running) {
          const auto delay = next - QDateTime::currentSecsSinceEpoch();
          QVERIFY(delay > 0 && delay <= 300);
        } else { QCOMPARE(next, 0); }
      }
    };
    QCOMPARE(call(R"({"method":"torrent-start-now","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    if (pluginAllowed) {
      QTRY_VERIFY_WITH_TIMEOUT(peer.hasPendingConnections(), 15000);
      auto* connection = peer.nextPendingConnection();
      QVERIFY(connection);
      QByteArray handshake;
      QVERIFY(QTest::qWaitFor([&] { handshake += connection->readAll(); return handshake.size() >= 68; }, 5000));
      QCOMPARE(handshake.mid(28, 20), QByteArray(reinterpret_cast<const char*>(originalHash.data()), 20));
      QCOMPARE(requests, 1);
      check(true, 1);
    } else {
      QTRY_COMPARE_WITH_TIMEOUT(lanRow(read(false).value("trackerStats").toArray()).value("announce"),
          QJsonValue("1 local clients discovered"), 10000);
      check(false, -1);
      QCOMPARE(requests, 0);
      QVERIFY(!peer.hasPendingConnections());
    }
    QCOMPARE(call(R"({"method":"torrent-stop","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    QTRY_COMPARE_WITH_TIMEOUT(lanRow(read(false).value("trackerStats").toArray()).value("announceState"),
        QJsonValue(0), 10000);
    check(false, -1);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
  }

  void reannounceSelectedTorrent_data() {
    QTest::addColumn<bool>("lowNoise");
    QTest::addColumn<bool>("showLowNoise");
    QTest::addColumn<int>("secondReply");
    QTest::addColumn<bool>("savedPeerCache");
    QTest::newRow("public-with-stopped-private") << false << false << int(MalformedPeers) << false;
    QTest::newRow("low-noise-default-hidden") << true << false << int(MalformedPeers) << false;
    QTest::newRow("low-noise-explicitly-visible") << true << true << int(MalformedPeers) << false;
    QTest::newRow("tracker-refusal") << false << false << int(Refusal) << false;
    QTest::newRow("embedded-null-in-refusal") << false << false << int(EmbeddedNull) << false;
    QTest::newRow("long-tracker-reason") << false << false << int(LongReason) << false;
    QTest::newRow("oversized-tracker-reason") << false << false << int(OversizedReason) << false;
    QTest::newRow("oversized-tracker-body") << false << false << int(OversizedBody) << false;
#ifndef TORRENT_DISABLE_EXTENSIONS
    QTest::newRow("saved-peer-cache") << false << false << int(Refusal) << true;
#endif
  }

  void reannounceSelectedTorrent() {
    QFETCH(bool, lowNoise);
    QFETCH(bool, showLowNoise);
    QFETCH(int, secondReply);
    QFETCH(bool, savedPeerCache);
    QTcpServer tracker;
    tracker.setProxy(QNetworkProxy::NoProxy);
    QVERIFY(tracker.listen(QHostAddress::LocalHost, 0));
    QTcpServer cachedPeer;
    QTcpServer learnedPeer;
    QElapsedTimer cacheStartup;
    if (savedPeerCache) {
      QVERIFY(cachedPeer.listen(QHostAddress(QStringLiteral("127.0.0.2")), 0));
      QVERIFY(learnedPeer.listen(QHostAddress(QStringLiteral("127.0.0.3")), 0));
    }
    const auto failureBody = [&]() -> QByteArray {
      switch (static_cast<TrackerReply>(secondReply)) {
      case MalformedPeers: return "d8:intervali3600e5:peersd1:ai1eee";
      case Refusal: return "d14:failure reason17:Owned RPC failuree";
      case EmbeddedNull: return "d14:failure reason3:" + QByteArray("a\0b", 3) + 'e';
      case LongReason:
      case OversizedReason: {
        const auto size = secondReply == LongReason ? 1025 : 8000;
        return "d14:failure reason" + QByteArray::number(size) + ':' + QByteArray(size, 'x') + 'e';
      }
      case OversizedBody: {
        const QByteArray extra(128 * 1024, 'x');
        return "d14:failure reason17:Owned RPC failure1:z" + QByteArray::number(extra.size()) + ':' + extra + 'e';
      }
      }
      return {};
    }();
    int announces = 0;
    std::function<void()> firstAnnounceReply;
    connect(&tracker, &QTcpServer::newConnection, &tracker, [&] {
      while (auto* socket = tracker.nextPendingConnection()) {
        const auto input = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, socket, [&, socket, input] {
          *input += socket->readAll();
          if (!input->contains("\r\n\r\n")) { return; }
          if (input->startsWith("GET /seed")) { return; }
          const bool announceRequest = input->startsWith("GET /announce?");
          if (announceRequest) { ++announces; }
          QByteArray body("d8:completei7e10:downloadedi9e10:incompletei2e8:intervali3600e12:min intervali1e5:peers0:e");
          if (savedPeerCache && announceRequest && announces == 1) {
            QByteArray compact(6, '\0');
            qToBigEndian(learnedPeer.serverAddress().toIPv4Address(), compact.data());
            qToBigEndian(learnedPeer.serverPort(), compact.data() + 4);
            body.chop(3);
            body += "12:" + compact + compact + 'e';
          }
          if (!lowNoise && announceRequest && announces == 2) { body = failureBody; }
          const auto sendReply = [connection = QPointer<QTcpSocket>(socket), body] {
            if (!connection) { return; }
            connection->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body);
            connection->disconnectFromHost();
          };
          if (!lowNoise && announceRequest && announces == 1) { firstAnnounceReply = sendReply; }
          else { sendReply(); }
        });
      }
    });
    existing_controls_fixture::Profile fixture(false, false, false);
    auto payload = fixture.original;
    payload.back() = static_cast<char>(payload.back() ^ 1);
    test::write(fixture.payload, payload);
    const auto original = test::read(fixture.state);
    auto torrent = core::Document::parse(original.toStdString());
    const auto* attributes = torrent ? torrent->find("attributes") : nullptr;
    QVERIFY(attributes);
    auto state = core::Document::parse(original.mid(attributes->begin, attributes->end - attributes->begin).toStdString());
    const auto announceBase = "http://127.0.0.1:" + QByteArray::number(tracker.serverPort()) + "/announce";
    const auto url = announceBase + "?owned=token";
    const auto seedBase = "http://127.0.0.1:" + QByteArray::number(tracker.serverPort()) + "/seed";
    const auto httpSeed = seedBase + "-http";
    const auto seedDisplay = QString::fromLatin1(seedBase + ", " + httpSeed);
    libtorrent::entry resume;
    resume["data"]["valid"] = 1;
    resume["data"]["blocks"] = libtorrent::entry::dictionary_type{};
    std::string checkedPieces(fixture.original.size() / 16384, '\1');
    checkedPieces.back() = '\0';
    resume["data"]["resume data"] = checkedPieces;
    QVERIFY(state && state->replaceValue("Plugin.xmwebui.xmui.dl.id", "i37e") &&
        state->replaceValue("parameters", "d25:stats.download.added.timei1700000432999ee") &&
        state->replaceValue("peersources", "l7:Trackere") &&
        state->replaceValue("flags", lowNoise ? "i16e" : "i0e") &&
        torrent->replaceValue("attributes", state->serialize()) &&
        torrent->replaceValue("resume", test::encoded(resume)) &&
        torrent->replaceValue("url-list", existing_controls_fixture::b((seedBase + "?private=url").toStdString())) &&
        torrent->replaceValue("httpseeds", "l" + existing_controls_fixture::b((httpSeed + "?private=http").toStdString()) + "e") &&
        torrent->replaceValue("announce", existing_controls_fixture::b(url.toStdString())));
    if (savedPeerCache) {
      libtorrent::entry peer;
      peer["ip"] = cachedPeer.serverAddress().toString().toStdString();
      peer["port"] = cachedPeer.serverPort();
      peer["udpport"] = 12345;
      libtorrent::entry skipped = peer;
      skipped["src"] = "DHT";
      skipped["port"] = 9;
      libtorrent::entry cache;
      cache["tracker_peers"] = libtorrent::entry::list_type{peer, peer, skipped};
      cache["future"] = "opaque";
      QVERIFY(torrent->replaceValue("tracker_cache", test::encoded(cache)));
    }
    test::write(fixture.state, QByteArray::fromStdString(torrent->serialize()));

    const auto* info = torrent->find("info");
    QVERIFY(info);
    auto privateInfo = core::Document::parse(core::encodeValue(*info).value());
    QVERIFY(privateInfo && privateInfo->replaceValue("name", "14:restricted.bin"));
    const auto rawInfo = privateInfo->serialize();
    const auto privateHash = QCryptographicHash::hash(QByteArray::fromStdString(rawInfo), QCryptographicHash::Sha1);
    const auto privateState = fixture.path + "/active/" + QString::fromLatin1(privateHash.toHex().toUpper()) + ".dat";
    auto privateTorrent = core::Document::parse("de");
    QVERIFY(privateTorrent && privateTorrent->replaceValue("info", rawInfo) &&
        privateTorrent->replaceValue("attributes", "d25:Plugin.xmwebui.xmui.dl.idi38e8:networksl3:I2Pe10:storetypesl1:Lee"));
    test::write(privateState, QByteArray::fromStdString(privateTorrent->serialize()));
    const auto downloadsPath = fixture.path + QStringLiteral("/downloads.config");
    const auto inventoryBytes = test::read(downloadsPath);
    auto inventory = core::Document::parse(inventoryBytes.toStdString());
    const auto* downloads = inventory ? inventory->find("downloads") : nullptr;
    QVERIFY(downloads && downloads->children.size() == 1);
    const auto& saved = downloads->children.front();
    const auto originalRow = inventoryBytes.mid(saved.begin, saved.end - saved.begin).toStdString();
    auto privateRow = core::Document::parse(originalRow);
    auto publicRow = core::Document::parse(originalRow);
    const auto encoded = existing_controls_fixture::b;
    const auto restoredError = "Saved owned disk error " + std::string(8193, 'x');
    QVERIFY(publicRow && publicRow->replaceValue("errorType", "i1e") &&
        publicRow->replaceValue("errorFlags", "i0e") &&
        publicRow->replaceValue("errorDetails", encoded(restoredError)));
    QVERIFY(privateRow && privateRow->replaceValue("torrent_hash", encoded(privateHash.toStdString())) &&
        privateRow->replaceValue("torrent", encoded(privateState.toStdString())) &&
        privateRow->replaceValue("save_file", "14:restricted.bin") &&
        privateRow->replaceValue("position", "i2e") &&
        inventory->replaceValue("downloads", "l" + publicRow->serialize() + privateRow->serialize() + "e"));
    test::write(downloadsPath, QByteArray::fromStdString(inventory->serialize()));

    const auto configPath = fixture.path + QStringLiteral("/biglybt.config");
    auto config = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(config && config->replaceValue("Peer Source Selection Default.Tracker", "i1e"));
    const auto configuredPort = reserveRpcPort();
    setListenerFields(*config, configuredPort, false);
    if (showLowNoise) { QVERIFY(config->replaceValue("Plugin.xmwebui.xmwebui.hidelownoise", "i0e")); }
    test::write(configPath, QByteArray::fromStdString(config->serialize()));

    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 15000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const auto port = static_cast<quint16>(listening.last().at(1).toUInt());
    QCOMPARE(int(port), configuredPort);
    const QByteArray basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto wire = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port, wire({})));
    QVERIFY(!token.isEmpty());
    const QByteArray session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto uploadRatio = [&] {
      const auto ratioReply = exchange(port, wire(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["uploadRatio"]}})", session));
      const auto ratio = QJsonDocument::fromJson(ratioReply.mid(ratioReply.indexOf("\r\n\r\n") + 4)).object();
      return ratio.value("arguments").toObject().value("torrents");
    };
    const auto errorReply = [&](const QByteArray& fields = R"(["error","errorString"])") {
      const auto reply = exchange(port, wire(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":)" +
          fields + "}}", session));
      return QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto errorFields = [&] {
      return errorReply().value("arguments").toObject().value("torrents");
    };
    const auto trackerList = [&] {
      const auto reply = exchange(port, wire(
          R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers"]}})", session));
      return QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object()
          .value("arguments").toObject().value("torrents");
    };
    const auto expectedTrackerList = [&](const QByteArray& url, const QString& pexName, const QString& cacheName) {
      const auto name = QString::fromLatin1(url);
      const QJsonArray trackers{QJsonObject{{"id", 1}, {"announce", name}, {"scrape", name}, {"tier", 0}},
          QJsonObject{{"id", PeerCacheTrackerId}, {"announce", cacheName}, {"scrape", cacheName}, {"tier", 0}},
          QJsonObject{{"id", HttpSeedTrackerId}, {"announce", seedDisplay}, {"scrape", seedDisplay}, {"tier", 0}},
          QJsonObject{{"id", PexTrackerId}, {"announce", pexName}, {"scrape", pexName}, {"tier", 0}},
          QJsonObject{{"id", IncomingTrackerId}, {"announce", ""}, {"scrape", ""}, {"tier", 0}}};
      return QJsonValue(QJsonArray{QJsonObject{{"trackers", trackers}}});
    };
    const auto verifyCache = [&](const QString& name, int state, int peers) {
      for (bool rpc2 : {false, true}) {
        const auto reply = exchange(port, wire(rpc2
            ? R"({"jsonrpc":"2.0","id":86,"method":"torrent_get","params":{"ids":[37],"fields":["trackers","tracker_stats"]}})"
            : R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers","trackerStats"]}})", session));
        const auto body = QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object();
        const auto rows = body.value(rpc2 ? "result" : "arguments").toObject().value("torrents").toArray();
        QCOMPARE(rows.size(), 1);
        const auto record = rows.first().toObject();
        const auto stats = record.value(rpc2 ? "tracker_stats" : "trackerStats").toArray().at(1).toObject();
        const auto tracker = record.value("trackers").toArray().at(1).toObject();
        QCOMPARE(stats.value("id"), QJsonValue(PeerCacheTrackerId));
        QCOMPARE(tracker.value("id"), stats.value("id"));
        QCOMPARE(tracker.value("announce"), QJsonValue(name));
        QCOMPARE(stats.value("host"), QJsonValue(name));
        QCOMPARE(stats.value(rpc2 ? "announce_state" : "announceState"), QJsonValue(state));
        QCOMPARE(stats.value(rpc2 ? "last_announce_peer_count" : "lastAnnouncePeerCount"), QJsonValue(peers));
      }
    };
    if (lowNoise && !showLowNoise) {
      QCOMPARE(trackerList(), QJsonValue(QJsonArray{}));
      const auto hiddenFiles = exchange(port, wire(
          R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["files"]}})", session));
      const auto body = QJsonDocument::fromJson(hiddenFiles.mid(hiddenFiles.indexOf("\r\n\r\n") + 4)).object();
      QCOMPARE(body.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{}));
    }
    if (!lowNoise) {
      QCOMPARE(trackerList(), expectedTrackerList(url, {}, QStringLiteral("Peer cache")));
      if (savedPeerCache) { verifyCache(QStringLiteral("Peer cache"), 0, -1); }
      const auto stopped = exchange(port, wire(
          R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers","trackerStats"]}})", session));
      const auto stoppedBody = QJsonDocument::fromJson(stopped.mid(stopped.indexOf("\r\n\r\n") + 4)).object();
      const auto trackerFields = stoppedBody.value("arguments").toObject().value("torrents").toArray().first().toObject();
      const auto stoppedStats = trackerFields.value("trackerStats").toArray();
      QCOMPARE(stoppedStats.size(), 5);
      const auto stoppedSeed = stoppedStats.at(2).toObject();
      QCOMPARE(stoppedSeed.value("id"), trackerFields.value("trackers").toArray().at(2).toObject().value("id"));
      QCOMPARE(stoppedSeed.value("announce"), QJsonValue(seedDisplay));
      QCOMPARE(stoppedSeed.value("host"), QJsonValue("HTTP Seeds"));
      QCOMPARE(stoppedSeed.value("announceState"), QJsonValue(0));
      QCOMPARE(stoppedSeed.value("seederCount"), QJsonValue(-1));
      QCOMPARE(uploadRatio(), QJsonValue(QJsonArray{QJsonObject{{"uploadRatio", -1}}}));
      QCOMPARE(errorFields(), QJsonValue(QJsonArray{QJsonObject{{"error", 3}, {"errorString", QString::fromStdString(restoredError)}}}));
      const auto reply = exchange(port, wire(
          R"({"method":"torrent-get","arguments":{"ids":[37,38],"fields":["id","recheckProgress"]}})", session));
      const auto result = QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object();
      QCOMPARE(result.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{
          QJsonObject{{"id", 37}, {"recheckProgress", 1.0}}, QJsonObject{{"id", 38}, {"recheckProgress", 1.0}}}));
    }
    const auto rpc = [&](const QByteArray& json) {
      const auto reply = exchange(port, wire(json, session));
      return QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object().value("result");
    };
    if (!lowNoise) {
      QCOMPARE(rpc(R"({"method":"torrent-stop","arguments":{"ids":[37]}})"), QJsonValue("success"));
      const QJsonArray healthy{QJsonObject{{"error", 0}, {"errorString", ""}}};
      QTRY_COMPARE_WITH_TIMEOUT(errorFields(), QJsonValue(healthy), 10000);
      const auto reopened = core::Document::parse(test::read(downloadsPath).toStdString());
      const auto savedAfterStop = reopened ? core::readLibrary(*reopened) : std::unexpected(core::LibraryError::EntryType);
      QVERIFY(savedAfterStop && savedAfterStop->downloads.size() == 2);
      QVERIFY(!savedAfterStop->downloads.front().restoredError);
    }
    const auto current = qvariant_cast<ui::Presentation>(rows.last().at(0));
    QVERIFY(current && current->items.size() == 2);
    const auto hash = QString::fromStdString(fixture.hash.hex());
    const auto target = std::ranges::find(current->items, hash, &ui::LibraryItem::hash);
    QVERIFY(target != current->items.end());
    QVERIFY(bridge.downloadAction({{target->hash, current->revision}}, core::DownloadAction::Start));
    const auto downloading = [&] {
      const auto latest = qvariant_cast<ui::Presentation>(rows.last().at(0));
      const auto row = std::ranges::find(latest->items, hash, &ui::LibraryItem::hash);
      return row != latest->items.end() && row->publicActivity == core::QueueTorrentState::Downloading;
    };
    QTRY_VERIFY_WITH_TIMEOUT(downloading(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(announces, 1, 15000);
    cacheStartup.start();
    if (!lowNoise) {
      const auto started = [&] {
        const auto response = exchange(port, wire(
            R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["startDate"]}})", session));
        return QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object();
      };
      if (engine::detail::managedQueueObserverRuntimePin()) {
        const auto startSeconds = [&] {
          const auto items = started().value("arguments").toObject().value("torrents").toArray();
          return items.isEmpty() ? qint64{0} : items.first().toObject().value("startDate").toInteger();
        };
        QTRY_VERIFY_WITH_TIMEOUT(startSeconds() > 0, 10000);
      } else {
        QTRY_VERIFY_WITH_TIMEOUT(started().value("result").toString().contains("current start time is unavailable"), 10000);
      }
      QVERIFY(firstAnnounceReply);
#ifdef BIGLYBTC_TRACKER_OBSERVATION_SDK
#ifdef BIGLYBTC_PEX_OBSERVATION_SDK
      const auto pexName = QStringLiteral("Connected to 0 peers (pending: pex=0, other=0)");
#else
      const auto pexName = QStringLiteral("Connected to ? peers (pending: pex=?, other=?)");
#endif
#ifndef TORRENT_DISABLE_EXTENSIONS
      const auto cacheName = QStringLiteral("Peer cache: used=0");
#else
      const auto cacheName = QStringLiteral("Peer cache");
#endif
      QCOMPARE(trackerList(), expectedTrackerList(announceBase, pexName, cacheName));
#endif
      if (savedPeerCache) { verifyCache(QStringLiteral("Peer cache: used=0"), 1, 1); }
      firstAnnounceReply();
#ifdef BIGLYBTC_TRACKER_OBSERVATION_SDK
      QTRY_COMPARE_WITH_TIMEOUT(trackerList(), expectedTrackerList(announceBase, pexName, cacheName), 10000);
      const auto activeTrackerStats = [&] {
        const auto response = exchange(port, wire(
            R"({"jsonrpc":"2.0","id":85,"method":"torrent_get","params":{"ids":[37],"fields":["tracker_stats"]}})",
            session));
        const auto body = QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object();
        const auto torrents = body.value("result").toObject().value("torrents").toArray();
        return torrents.isEmpty() ? QJsonArray{} : torrents.first().toObject().value("tracker_stats").toArray();
      };
      QJsonObject stats;
      const auto completedAnnounce = [&] {
        const auto rows = activeTrackerStats();
        stats = rows.isEmpty() ? QJsonObject{} : rows.first().toObject();
        return stats.value("last_announce_succeeded") == QJsonValue(true) &&
            stats.value("last_announce_time").toInteger() > 0;
      };
      QTRY_VERIFY_WITH_TIMEOUT(completedAnnounce(), 10000);
      const auto activeStats = activeTrackerStats();
      QCOMPARE(activeStats.size(), 5);
      const auto activeSeeds = activeStats.at(2).toObject();
      QCOMPARE(activeSeeds.value("id"), QJsonValue(HttpSeedTrackerId));
      QCOMPARE(activeSeeds.value("announce"), QJsonValue(seedDisplay));
      QCOMPARE(activeSeeds.value("announce_state"), QJsonValue(1));
      QCOMPARE(activeSeeds.value("seeder_count"), QJsonValue(2));
      QCOMPARE(stats.size(), 26);
      QCOMPARE(stats.value("announce"), QJsonValue(QString::fromLatin1(announceBase)));
      QCOMPARE(stats.value("id"), QJsonValue(1));
      QCOMPARE(stats.value("announce_state"), QJsonValue(1));
      QCOMPARE(stats.value("has_announced"), QJsonValue(true));
      QCOMPARE(stats.value("last_announce_peer_count"), QJsonValue(savedPeerCache ? 2 : 0));
      QCOMPARE(stats.value("last_announce_result"), QJsonValue("OK"));
      QCOMPARE(stats.value("seeder_count"), QJsonValue(7));
      QCOMPARE(stats.value("leecher_count"), QJsonValue(2));
      QCOMPARE(stats.value("download_count"), QJsonValue(9));
      QVERIFY(stats.value("next_announce_time").toInteger() > stats.value("last_announce_time").toInteger());
#endif
      if (savedPeerCache) {
        QTRY_VERIFY_WITH_TIMEOUT(learnedPeer.hasPendingConnections(), 6000);
        verifyCache(QStringLiteral("Peer cache: used=0"), 1, 2);
      }
    }
    if (!lowNoise) {
      QCOMPARE(uploadRatio(), QJsonValue(QJsonArray{QJsonObject{{"uploadRatio", 1.0}}}));
#ifdef BIGLYBTC_TRACKER_OBSERVATION_SDK
      const QJsonArray healthy{QJsonObject{{"error", 0}, {"errorString", ""}}};
      QTRY_COMPARE_WITH_TIMEOUT(errorFields(), QJsonValue(healthy), 10000);
      const auto initialRequest = QByteArrayLiteral(
          R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["id","addedDate","name","totalSize",)"
          R"("error","errorString","eta","isFinished","isStalled","leftUntilDone","metadataPercentComplete",)"
          R"("peersConnected","peersGettingFromUs","peersSendingToUs","percentDone","queuePosition","rateDownload",)"
          R"("rateUpload","recheckProgress","seedRatioMode","seedRatioLimit","sizeWhenDone","status","trackers",)"
          R"("downloadDir","uploadedEver","uploadRatio","webseedsSendingToUs"]}})");
      QJsonObject initial;
      const auto startupSucceeded = [&] {
        const auto response = exchange(port, wire(initialRequest, session));
        initial = QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object();
        return initial.value("result") == QJsonValue("success");
      };
      QTRY_VERIFY_WITH_TIMEOUT(startupSucceeded(), 10000);
      const auto initialRows = initial.value("arguments").toObject().value("torrents").toArray();
      QCOMPARE(initialRows.size(), 1);
      const auto initialRow = initialRows.first().toObject();
      QCOMPARE(initialRow.size(), 29); // 28 requested fields plus status.biglybt.
      QCOMPARE(initialRow.value("addedDate"), QJsonValue(1700000432));
      QCOMPARE(initialRow.value("error"), QJsonValue(0));
      QCOMPARE(initialRow.value("status"), QJsonValue(4));
      QCOMPARE(initialRow.value("peersSendingToUs"), QJsonValue(0));
#else
      QTRY_VERIFY_WITH_TIMEOUT(errorReply().value("result").toString().contains("tracker error observation is unavailable"), 10000);
#endif
    }
    QCOMPARE(rpc(R"({"method":"torrent-reannounce","arguments":{"ids":[999]}})"), QJsonValue("success"));
    QCOMPARE(announces, 1);
    if (savedPeerCache) {
      const auto remaining = 15500 - cacheStartup.elapsed();
      if (remaining > 0) { QTest::qWait(static_cast<int>(remaining)); }
      QVERIFY(!cachedPeer.hasPendingConnections());
    }
    QCOMPARE(rpc(R"({"method":"torrent-reannounce","arguments":{"ids":[38,37]}})"), QJsonValue("success"));
    if (lowNoise && !showLowNoise) {
      QTest::qWait(1600);
      QCOMPARE(announces, 1);
    } else {
      QTRY_COMPARE_WITH_TIMEOUT(announces, 2, 15000);
    }
    if (!lowNoise) {
#if defined(BIGLYBTC_TRACKER_FAILURE_REASON_SDK) && defined(BIGLYBTC_TRACKER_OBSERVATION_SDK)
      if (secondReply == Refusal || secondReply == EmbeddedNull || secondReply == LongReason) {
        auto message = QStringLiteral("Failed (Owned RPC failure)");
        if (secondReply == EmbeddedNull) { message = QString::fromUtf8("Failed (a\0b)", 12); }
        if (secondReply == LongReason) { message = "Failed (" + QString(1025, 'x') + ')'; }
        const QJsonArray expected{QJsonObject{{"error", 2}, {"errorString", message}}};
        QTRY_COMPARE_WITH_TIMEOUT(errorFields(), QJsonValue(expected), 10000);
      } else if (secondReply == OversizedReason) {
        QTRY_VERIFY_WITH_TIMEOUT(errorReply().value("result").toString().contains("tracker error text is unavailable"), 10000);
        QCOMPARE(errorReply(R"(["error"])").value("arguments").toObject().value("torrents"),
            QJsonValue(QJsonArray{QJsonObject{{"error", 2}}}));
      } else
#endif
      {
        QTRY_VERIFY_WITH_TIMEOUT(errorReply().value("result").toString().contains("tracker error observation is unavailable"), 10000);
      }
    }
    if (savedPeerCache) {
      QTRY_VERIFY_WITH_TIMEOUT(cachedPeer.hasPendingConnections(), 6000);
      verifyCache(QStringLiteral("Peer cache: used=2"), 1, 2);
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
    QCOMPARE(test::read(fixture.payload), payload);
    if (savedPeerCache) {
      const auto stateAfter = core::Document::parse(test::read(fixture.state).toStdString());
      const auto* cache = stateAfter ? stateAfter->find("tracker_cache") : nullptr;
      const auto* peers = cache ? cache->find("tracker_peers") : nullptr;
      QVERIFY(cache && cache->find("future") && cache->find("future")->bytes == "opaque");
      QVERIFY(peers && peers->type == core::Node::Type::List && peers->children.size() == 3);
      const auto savedPeer = [&](int port) {
        return std::ranges::find_if(peers->children, [&](const auto& entry) {
          const auto* tcp = entry.find("port");
          return tcp && tcp->integer == port;
        });
      };
      const auto restored = savedPeer(cachedPeer.serverPort());
      const auto learned = savedPeer(learnedPeer.serverPort());
      const auto preserved = savedPeer(9);
      QVERIFY(restored != peers->children.end() && restored->find("udpport") &&
          restored->find("udpport")->integer == 12345);
      QVERIFY(learned != peers->children.end() && learned->find("src") && learned->find("src")->bytes == "Tracker" &&
          learned->find("ip") && learned->find("ip")->bytes == "127.0.0.3");
      QVERIFY(preserved != peers->children.end() && preserved->find("src") && preserved->find("src")->bytes == "DHT");
    }
    const auto savedAfter = core::Document::parse(test::read(downloadsPath).toStdString());
    const auto* rowsAfter = savedAfter ? savedAfter->find("downloads") : nullptr;
    QVERIFY(rowsAfter && rowsAfter->children.size() == 2);
    const auto selectedAfter = std::ranges::find_if(rowsAfter->children, [&](const core::Node& row) {
      const auto* value = row.find("torrent_hash");
      return value && QByteArray(value->bytes.data(), value->bytes.size()).toHex().toUpper() == hash.toLatin1();
    });
    QVERIFY(selectedAfter != rowsAfter->children.end());
    QVERIFY(!selectedAfter->find("errorType") && !selectedAfter->find("errorDetails") && !selectedAfter->find("errorFlags"));
    const auto* downloaded = selectedAfter->find("downloaded");
    const auto* uploaded = selectedAfter->find("uploaded");
    QVERIFY(downloaded && uploaded);
    QCOMPARE(downloaded->integer, std::int64_t{49152});
    QCOMPARE(uploaded->integer, std::int64_t{49152});
  }

  void trackerHistoryAcrossRestart_data() {
    QTest::addColumn<bool>("scrape");
    QTest::addColumn<bool>("proxy");
    QTest::newRow("announce-counts-only") << false << false;
    QTest::newRow("http-proxy-no-scrape-deadline") << false << true;
    QTest::newRow("regular-scrape") << true << false;
  }

  void trackerHistoryAcrossRestart() {
    QFETCH(bool, scrape);
    QFETCH(bool, proxy);
    existing_controls_fixture::Profile fixture(true, false, false);
    const auto bytes = fixture.hash.bytes();
    const QByteArray hash(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    int scrapes = 0, announces = 0;
    bool restarted = false;
    QTcpServer tracker;
    tracker.setProxy(QNetworkProxy::NoProxy);
    QVERIFY(tracker.listen(QHostAddress::LocalHost, 0));
    const auto url = "http://127.0.0.1:" + std::to_string(tracker.serverPort()) + "/announce";
    // The owned server answers proxy requests itself. Absolute-form targets
    // prove that the tracker client actually used the configured proxy.
    const auto announcePrefix = proxy ? "GET " + QByteArray::fromStdString(url) + "?" : QByteArray("GET /announce?");
    connect(&tracker, &QTcpServer::newConnection, &tracker, [&] {
      while (auto* socket = tracker.nextPendingConnection()) {
        const auto input = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, socket, [&, socket, input] {
          *input += socket->readAll();
          if (!input->contains("\r\n\r\n")) { return; }
          const QByteArray counts = "8:completei7e10:downloadedi9e10:incompletei2e";
          QByteArray body;
          if (input->startsWith("GET /scrape?")) {
            ++scrapes;
            body = "d5:filesd20:" + hash + "d" + counts + "eee";
          } else {
            QVERIFY(input->startsWith(announcePrefix));
            if (!input->contains("event=stopped")) { ++announces; }
            body = "d";
            if (!scrape && !restarted && !input->contains("event=stopped")) { body += counts; }
            body += "8:intervali3600e5:peers0:e";
          }
          socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) +
              "\r\nConnection: close\r\n\r\n" + body);
          socket->disconnectFromHost();
        });
      }
    });
    auto torrent = core::Document::parse(test::read(fixture.state).toStdString());
    QVERIFY(torrent && torrent->replaceValue("announce", existing_controls_fixture::b(url)));
    libtorrent::entry resume;
    resume["data"]["valid"] = 1;
    resume["data"]["blocks"] = libtorrent::entry::dictionary_type{};
    resume["data"]["resume data"] = std::string("\0\1\1\1", 4);
    QVERIFY(torrent->replaceValue("resume", test::encoded(resume)));
    auto attrs = core::Document::parse(core::encodeValue(*torrent->find("attributes")).value());
    QVERIFY(attrs && attrs->replaceValue("Plugin.xmwebui.xmui.dl.id", "i37e") &&
        attrs->replaceValue("peersources", "l7:Trackere") && torrent->replaceValue("attributes", attrs->serialize()));
    test::write(fixture.state, QByteArray::fromStdString(torrent->serialize()));

    const auto configPath = fixture.path + "/biglybt.config";
    auto config = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(config && config->replaceValue("Peer Source Selection Default.Tracker", "i1e"));
    if (proxy) {
      QVERIFY(config->replaceValue("Enable.Proxy", "i1e"));
      QVERIFY(config->replaceValue("Enable.SOCKS", "i0e"));
      QVERIFY(config->replaceValue("Server Enable UDP", "i0e"));
      QVERIFY(config->replaceValue("Proxy.Host", existing_controls_fixture::b("127.0.0.1")));
      QVERIFY(config->replaceValue("Proxy.Port", existing_controls_fixture::b(std::to_string(tracker.serverPort()))));
    }
    const auto port = reserveRpcPort();
    setListenerFields(*config, port, false);
    test::write(configPath, QByteArray::fromStdString(config->serialize()));
    app::SessionBridge bridge;
    QSignalSpy ready(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && ready.size() >= 1, 15000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_COMPARE_WITH_TIMEOUT(listening.size(), 1, 10000);
    QByteArray session;
    const auto call = [&](const QByteArray& body) {
      const auto request = "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\nAuthorization: Basic " + QByteArray("generated-user:generated-token").toBase64() +
          "\r\n" + session + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
      return exchange(port, request);
    };
    const auto token = sessionId(call({}));
    QVERIFY(!token.isEmpty());
    session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto result = [&](const QByteArray& request) {
      const auto reply = call(request);
      return QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto row = [&](bool modern) {
      const auto response = result(modern
          ? R"({"jsonrpc":"2.0","id":1,"method":"torrent_get","params":{"ids":[37],"fields":["tracker_stats"]}})"
          : R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackerStats"]}})");
      const auto rows = response.value(modern ? "result" : "arguments").toObject().value("torrents").toArray();
      if (rows.size() != 1) { return QJsonObject{}; }
      const auto stats = rows.first().toObject().value(modern ? "tracker_stats" : "trackerStats").toArray();
      return stats.isEmpty() ? QJsonObject{} : stats.first().toObject();
    };
    const auto check = [&](bool active) {
      for (const bool modern : {false, true}) {
        const auto fields = row(modern);
        QCOMPARE(fields.value("announce"), QJsonValue(QString::fromStdString(url)));
        QCOMPARE(fields.value(modern ? "announce_state" : "announceState"), QJsonValue(active ? 1 : 0));
        QCOMPARE(fields.value(modern ? "last_announce_result" : "lastAnnounceResult"), QJsonValue(active ? "OK" : "Scrape OK"));
        QCOMPARE(fields.value(modern ? "seeder_count" : "seederCount"), QJsonValue(7));
        QCOMPARE(fields.value(modern ? "leecher_count" : "leecherCount"), QJsonValue(2));
        QCOMPARE(fields.value(modern ? "download_count" : "downloadCount"), QJsonValue(9));
        const auto last = fields.value(modern ? "last_announce_time" : "lastAnnounceTime").toInteger();
        QVERIFY(last > 0);
        if (!active) {
          const auto next = fields.value(modern ? "next_announce_time" : "nextAnnounceTime");
          if (proxy) { QCOMPARE(next, QJsonValue(0)); }
          else { QVERIFY(next.toInteger() > last); }
        }
      }
    };
    const QByteArray start = R"({"method":"torrent-start","arguments":{"ids":[37]}})";
    QCOMPARE(result(start).value("result"), QJsonValue("success"));
    QTRY_VERIFY_WITH_TIMEOUT(announces > 0, 15000);
    if (scrape) { QTRY_VERIFY_WITH_TIMEOUT(scrapes > 0, 25000); }
    QTRY_COMPARE_WITH_TIMEOUT(row(false).value("downloadCount"), QJsonValue(9), 10000);
    check(true);
    QCOMPARE(result(R"({"method":"torrent-stop","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    QTRY_COMPARE_WITH_TIMEOUT(row(false).value("lastAnnounceResult"), QJsonValue("Scrape OK"), 15000);
    check(false);
    restarted = true;
    const auto before = announces;
    QCOMPARE(result(start).value("result"), QJsonValue("success"));
    QTRY_VERIFY_WITH_TIMEOUT(announces > before, 15000);
    QTRY_COMPARE_WITH_TIMEOUT(row(false).value("lastAnnounceResult"), QJsonValue("OK"), 15000);
    check(true);
    QCOMPARE(scrapes, scrape ? 1 : 0);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
  }

  void peerCacheWaitsForTheOtherTrackerToFail() {
#ifndef TORRENT_DISABLE_EXTENSIONS
    QTcpServer trackers;
    QTcpServer cachedPeer;
    trackers.setProxy(QNetworkProxy::NoProxy);
    cachedPeer.setProxy(QNetworkProxy::NoProxy);
    QVERIFY(trackers.listen(QHostAddress::LocalHost, 0));
    QVERIFY(cachedPeer.listen(QHostAddress(QStringLiteral("127.0.0.2")), 0));
    const auto base = "http://127.0.0.1:" + std::to_string(trackers.serverPort());
    const auto primary = base + "/announce-primary";
    const auto backup = base + "/announce-backup";
    int primaryFailures = 0, backupReplies = 0, backupFailures = 0;
    bool backupOnline = true;
    connect(&trackers, &QTcpServer::newConnection, &trackers, [&] {
      while (auto* socket = trackers.nextPendingConnection()) {
        const auto request = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QTcpSocket::readyRead, socket, [&, socket, request] {
          *request += socket->readAll();
          if (!request->contains("\r\n\r\n")) { return; }
          const bool backupRequest = request->startsWith("GET /announce-backup?");
          QByteArray response = "d14:failure reason16:Tracker offline!e";
          if (request->startsWith("GET /announce-primary?")) { ++primaryFailures; }
          if (backupRequest) {
            if (backupOnline) {
              ++backupReplies;
              response = "d8:intervali3600e12:min intervali1e5:peers0:e";
            } else { ++backupFailures; }
          }
          socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(response.size()) +
              "\r\nConnection: close\r\n\r\n" + response);
          socket->disconnectFromHost();
        });
      }
    });
    existing_controls_fixture::Profile fixture(false, false, false);
    auto payload = fixture.original;
    payload.back() = static_cast<char>(payload.back() ^ 1);
    test::write(fixture.payload, payload);
    const auto encode = existing_controls_fixture::b;
    auto torrent = core::Document::parse(test::read(fixture.state).toStdString());
    QVERIFY(torrent && torrent->replaceValue("announce", encode(primary)) &&
        torrent->replaceValue("announce-list", "ll" + encode(primary) + "el" + encode(backup) + "ee"));
    auto attributes = core::Document::parse(core::encodeValue(*torrent->find("attributes")).value());
    QVERIFY(attributes && attributes->replaceValue("peersources", "l7:Trackere") &&
        attributes->replaceValue("Plugin.xmwebui.xmui.dl.id", "i37e") &&
        torrent->replaceValue("attributes", attributes->serialize()));
    libtorrent::entry peerCache;
    libtorrent::entry peer;
    peer["ip"] = "127.0.0.2";
    peer["port"] = cachedPeer.serverPort();
    peerCache["tracker_peers"] = libtorrent::entry::list_type{peer};
    libtorrent::entry resume;
    resume["data"]["valid"] = 1;
    resume["data"]["blocks"] = libtorrent::entry::dictionary_type{};
    resume["data"]["resume data"] = std::string("\1\1\1\0", 4);
    QVERIFY(torrent->replaceValue("tracker_cache", test::encoded(peerCache)) &&
        torrent->replaceValue("resume", test::encoded(resume)));
    test::write(fixture.state, QByteArray::fromStdString(torrent->serialize()));

    const auto configPath = fixture.path + "/biglybt.config";
    auto config = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(config && config->replaceValue("Peer Source Selection Default.Tracker", "i1e"));
    const auto port = reserveRpcPort();
    setListenerFields(*config, port, false);
    test::write(configPath, QByteArray::fromStdString(config->serialize()));
    app::SessionBridge bridge;
    QSignalSpy ready(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && ready.size() >= 1, 15000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_COMPARE_WITH_TIMEOUT(listening.size(), 1, 10000);
    QByteArray session;
    const auto call = [&](const QByteArray& body) {
      const auto request = "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\nAuthorization: Basic " + QByteArray("generated-user:generated-token").toBase64() +
          "\r\n" + session + "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body;
      return exchange(port, request);
    };
    const auto token = sessionId(call({}));
    QVERIFY(!token.isEmpty());
    session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto result = [&](const QByteArray& request) {
      const auto reply = call(request);
      return QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto verifyCache = [&](bool used) {
      for (bool modern : {false, true}) {
        const auto reply = result(modern
            ? R"({"jsonrpc":"2.0","id":1,"method":"torrent_get","params":{"ids":[37],"fields":["tracker_stats"]}})"
            : R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackerStats"]}})");
        const auto rows = reply.value(modern ? "result" : "arguments").toObject().value("torrents").toArray();
        QCOMPARE(rows.size(), 1);
        const auto stats = rows.first().toObject().value(modern ? "tracker_stats" : "trackerStats").toArray();
        const auto cache = std::ranges::find_if(stats, [](const QJsonValue& row) {
          return row.toObject().value("id").toInt() == PeerCacheTrackerId;
        });
        QVERIFY(cache != stats.end());
        const auto fields = (*cache).toObject();
        QCOMPARE(fields.value("host"), QJsonValue(used ? "Peer cache: used=1" : "Peer cache: used=0"));
        QCOMPARE(fields.value(modern ? "last_announce_peer_count" : "lastAnnouncePeerCount"), QJsonValue(1));
      }
    };
    QCOMPARE(result(R"({"method":"torrent-start","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    QTRY_VERIFY_WITH_TIMEOUT(primaryFailures > 0 && backupReplies > 0, 15000);
    // Start counting after the fixture replies and allow the owner to process
    // its first announce alert before the 15-second fallback threshold.
    QTest::qWait(17500);
    QVERIFY(!cachedPeer.hasPendingConnections());
    verifyCache(false);

    backupOnline = false;
    QCOMPARE(result(R"({"method":"torrent-reannounce","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
    QTRY_VERIFY_WITH_TIMEOUT(backupFailures > 0, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(cachedPeer.hasPendingConnections(), 7000);
    verifyCache(true);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
#else
    QSKIP("Tracker peer cache requires libtorrent extensions");
#endif
  }

  void uploadRatioRestoresSavedCounters_data() {
    QTest::addColumn<QVariantMap>("counters");
    QTest::addColumn<int>("seedCopies");
    QTest::addColumn<double>("expected");
    QTest::addColumn<bool>("skipFile");
    QTest::newRow("only-ever-seeded") <<
        QVariantMap{{"downloaded", 0}, {"uploaded", 32768}, {"completedbytes", 65536}} << 1 << 0.5 << false;
    QTest::newRow("only-ever-seeded-zero-copies") <<
        QVariantMap{{"downloaded", 0}, {"uploaded", 32768}, {"completedbytes", 65536}} << 0 << -1.0 << false;
    QTest::newRow("skipped-file-reconstructed") <<
        QVariantMap{{"downloaded", 0}, {"uploaded", 32768}, {"completedbytes", 0}} << 1 << 0.5 << true;
    QTest::newRow("oversized-completed-count") <<
        QVariantMap{{"downloaded", 0}, {"uploaded", 32768}, {"completedbytes", 65537}} << 1 << -1.0 << false;
    QTest::newRow("unpaired-totals") << QVariantMap{{"downloaded", 321}} << 1 << -1.0 << false;
    QTest::newRow("legacy-hash-failures") <<
        QVariantMap{{"downloaded", 32768}, {"uploaded", 16384}, {"hashfails", 1}} << 1 << 1.0 << false;
    QTest::newRow("lost-bad-payload-counts") <<
        QVariantMap{{"downloaded", 32768}, {"uploaded", 16384}, {"BiglyBTC.badPayloadCountersLost", 1}} << 1 << 0.0 << false;
    QTest::newRow("lost-transfer-baseline") <<
        QVariantMap{{"downloaded", 32768}, {"uploaded", 16384}, {"BiglyBTC.transferTotalsLost", 1}} << 1 << 0.0 << false;
  }

  void uploadRatioRestoresSavedCounters() {
    QFETCH(QVariantMap, counters);
    QFETCH(int, seedCopies);
    QFETCH(double, expected);
    QFETCH(bool, skipFile);
    const bool lost = counters.contains("BiglyBTC.badPayloadCountersLost") ||
        counters.contains("BiglyBTC.transferTotalsLost");
    existing_controls_fixture::Profile fixture(lost, false, false);
    auto metadata = core::Document::parse(test::read(fixture.state).toStdString());
    const auto* attributes = metadata ? metadata->find("attributes") : nullptr;
    QVERIFY(attributes);
    auto savedAttributes = core::Document::parse(core::encodeValue(*attributes).value());
    QVERIFY(savedAttributes && savedAttributes->replaceValue("Plugin.xmwebui.xmui.dl.id", "i37e") &&
        metadata->replaceValue("attributes", savedAttributes->serialize()));
    if (lost) {
      libtorrent::entry resume;
      resume["data"]["valid"] = 1;
      resume["data"]["blocks"] = libtorrent::entry::dictionary_type{};
      auto pieces = std::string(fixture.original.size()/16384,'\1');
      pieces.front() = '\0';
      resume["data"]["resume data"] = pieces;
      QVERIFY(metadata->replaceValue("resume",test::encoded(resume)));
    }
    test::write(fixture.state, QByteArray::fromStdString(metadata->serialize()));

    const auto inventoryPath = fixture.path + QStringLiteral("/downloads.config");
    auto inventory = core::Document::parse(test::read(inventoryPath).toStdString());
    const auto* downloads = inventory ? inventory->find("downloads") : nullptr;
    QVERIFY(downloads && downloads->children.size() == 1);
    auto download = core::Document::parse(core::encodeValue(downloads->children.front()).value());
    QVERIFY(download);
    for (auto value = counters.cbegin(); value != counters.cend(); ++value) {
      QVERIFY(download->replaceValue(value.key().toStdString(), "i" + std::to_string(value->toLongLong()) + "e"));
    }
    if (skipFile) { QVERIFY(download->replaceValue("file_priorities", "li0ee")); }
    QVERIFY(inventory->replaceValue("downloads", "l" + download->serialize() + "e"));
    test::write(inventoryPath, QByteArray::fromStdString(inventory->serialize()));

    const auto port = static_cast<quint16>(reserveRpcPort());
    const auto configPath = fixture.path + QStringLiteral("/biglybt.config");
    auto config = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(config && config->replaceValue("StartStopManager_iAddForSeedingDLCopyCount",
        "i" + std::to_string(seedCopies) + "e"));
    setListenerFields(*config, port, false);
    test::write(configPath, QByteArray::fromStdString(config->serialize()));

    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 15000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const QByteArray basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto wire = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port, wire({})));
    QVERIFY(!token.isEmpty());
    const QByteArray session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto ratio = [&] {
      const auto reply = exchange(port,
          wire(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["uploadRatio"]}})", session));
      return QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto restored = ratio();
    if (lost) {
      const QString unavailable = QStringLiteral("The selected torrent's share ratio is unavailable.");
      QCOMPARE(restored.value("result").toString(), unavailable);
      const auto current = qvariant_cast<ui::Presentation>(rows.last().at(0));
      QVERIFY(current && current->items.size() == 1);
      const auto& target = current->items.front();
      QVERIFY(bridge.downloadAction({{target.hash, current->revision}}, core::DownloadAction::Start));
      const auto downloading = [&] {
        const auto latest = qvariant_cast<ui::Presentation>(rows.last().at(0));
        return latest->items.front().publicActivity == core::QueueTorrentState::Downloading;
      };
      QTRY_VERIFY_WITH_TIMEOUT(downloading(), 15000);
      QCOMPARE(ratio().value("result").toString(), unavailable);
    } else {
      QCOMPARE(restored.value("result").toString(), QStringLiteral("success"));
      QCOMPARE(restored.value("arguments").toObject().value("torrents"),
          QJsonValue(QJsonArray{QJsonObject{{"uploadRatio", expected}}}));
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
  }

  void dormantSeedUsesRestoredShareRatioForAdmission_data() {
    QTest::addColumn<bool>("malformedDownloadCredit");
    QTest::newRow("original-defaults") << false;
    QTest::newRow("unused-malformed-download-credit") << true;
  }

  void dormantSeedUsesRestoredShareRatioForAdmission() {
    QFETCH(bool, malformedDownloadCredit);
    existing_controls_fixture::Profile fixture(false,false,false);
    const auto firstState = test::read(fixture.state).toStdString();
    const auto inventoryPath = fixture.path + QStringLiteral("/downloads.config");
    auto inventory = core::Document::parse(test::read(inventoryPath).toStdString());
    const auto* entries = inventory ? inventory->find("downloads") : nullptr;
    QVERIFY(entries && entries->children.size() == 1);
    const auto rowSource = core::encodeValue(entries->children.front()).value();
    const auto encode = existing_controls_fixture::b;
    std::string list = "l";
    QString priorityHash;
    for (bool priority : {false,true}) {
      auto metadata = core::Document::parse(firstState);
      const auto* rawInfo = metadata ? metadata->find("info") : nullptr;
      const auto* rawAttributes = metadata ? metadata->find("attributes") : nullptr;
      QVERIFY(rawInfo && rawAttributes);
      auto info = core::Document::parse(core::encodeValue(*rawInfo).value());
      auto attributes = core::Document::parse(core::encodeValue(*rawAttributes).value());
      const auto name = priority ? "partial-ratio-seed.bin" : "sample.bin";
      QVERIFY(info && info->replaceValue("name",encode(name)) && attributes &&
          attributes->replaceValue("parameters","d8:dndflagsi0ee"));
      const auto infoBytes = info->serialize();
      const auto digest = QCryptographicHash::hash(QByteArray::fromStdString(infoBytes),QCryptographicHash::Sha1);
      const auto hash = QString::fromLatin1(digest.toHex().toUpper());
      if (priority) { priorityHash = hash; }
      const auto state = fixture.path + "/active/" + hash + ".dat";
      libtorrent::entry resume;
      resume["data"]["valid"] = 1;
      resume["data"]["blocks"] = libtorrent::entry::dictionary_type{};
      resume["data"]["resume data"] = std::string(fixture.original.size()/16384,'\1');
      QVERIFY(metadata->replaceValue("info",infoBytes) && metadata->replaceValue("attributes",attributes->serialize()) &&
          metadata->replaceValue("resume",test::encoded(resume)));
      test::write(fixture.root.path()+"/data/"+QString::fromLatin1(name),fixture.original);
      test::write(state,QByteArray::fromStdString(metadata->serialize()));
      auto row = core::Document::parse(rowSource);
      QVERIFY(row && row->replaceValue("torrent_hash",encode(digest.toStdString())) &&
          row->replaceValue("torrent",encode(state.toStdString())) && row->replaceValue("save_file",encode(name)) &&
          row->replaceValue("position",priority?"i2e":"i1e") && row->replaceValue("state","i75e") &&
          row->replaceValue("completedbytes","i65536e") && row->replaceValue("secondsOnlySeeding","i7200e") &&
          row->replaceValue("downloaded",priority?"i0e":"i65536e") &&
          row->replaceValue("uploaded",priority?"i32768e":"i131072e"));
      list += row->serialize();
    }
    QVERIFY(inventory->replaceValue("downloads",list+"e"));
    test::write(inventoryPath,QByteArray::fromStdString(inventory->serialize()));
    const auto configPath = fixture.path + QStringLiteral("/biglybt.config");
    auto config = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(config && config->replaceValue("max active torrents","i1e") &&
        config->replaceValue("StartStopManager_iRankType","i0e") &&
        config->replaceValue("StartStopManager_iFirstPriority_Type","i1e") &&
        config->replaceValue("StartStopManager_iFirstPriority_ShareRatio","i1000e") &&
        config->replaceValue("StartStopManager_iFirstPriority_SeedingMinutes","i0e") &&
        config->replaceValue("StartStopManager_iFirstPriority_DLMinutes","i0e") &&
        config->replaceValue("StartStopManager_bFirstPriority_ignore0Peer","i0e") &&
        config->replaceValue("StartStopManager_bIgnore0Peers","i0e"));
    if (malformedDownloadCredit) {
      QVERIFY(config->replaceValue("StartStopManager_bAddForDownloadingSR1","7:invalid"));
    }
    test::write(configPath,QByteArray::fromStdString(config->serialize()));
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady);
    QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    const auto firstAdmitted = [&]() -> QString {
      if (rows.isEmpty()) { return {}; }
      const auto current = qvariant_cast<ui::Presentation>(rows.last().at(0));
      if (!current) { return {}; }
      const auto found = std::ranges::find_if(current->items,[](const auto& row) { return row.providerAdmission != 0; });
      return found == current->items.end() ? QString{} : found->hash;
    };
    QTRY_VERIFY_WITH_TIMEOUT(!firstAdmitted().isEmpty(),20000);
    QCOMPARE(firstAdmitted(),priorityHash);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,20000);
  }

  void uploadRatioUsesAuthoritativeFileState_data() {
    QTest::addColumn<bool>("compactWanted");
    QTest::addColumn<bool>("queued");
    QTest::addColumn<bool>("backup");
    QTest::newRow("newer-cached-file-count") << false << false << false;
    QTest::newRow("explicitly-wanted-compact-file") << true << false << false;
    QTest::newRow("queued-selected-files-complete-in-cache") << false << true << false;
    QTest::newRow("queued-missing-primary-with-recoverable-backup") << false << true << true;
  }

  void uploadRatioUsesAuthoritativeFileState() {
    QFETCH(bool, compactWanted);
    QFETCH(bool, queued);
    QFETCH(bool, backup);
    test::OwnedEngineFixture fixture(true);
    saveId(fixture,37);
    const auto inventoryPath = fixture.profile + QStringLiteral("/downloads.config");
    auto inventory = core::Document::parse(test::read(inventoryPath).toStdString());
    const auto* downloads = inventory ? inventory->find("downloads") : nullptr;
    QVERIFY(downloads && downloads->children.size() == 1);
    auto row = core::Document::parse(core::encodeValue(downloads->children.front()).value());
    QVERIFY(row && row->replaceValue("state",queued ? "i75e" : "i70e") &&
        row->replaceValue("completedbytes",queued ? "i65536e" : "i0e") &&
        row->replaceValue("uploaded","i32768e") &&
        row->replaceValue("file_priorities","li1ei0ee") &&
        inventory->replaceValue("downloads","l"+row->serialize()+"e"));
    test::write(inventoryPath,QByteArray::fromStdString(inventory->serialize()));

    const auto metadataBefore = test::read(fixture.stateFile);
    auto metadata = core::Document::parse(metadataBefore.toStdString());
    const auto* attributes = metadata ? metadata->find("attributes") : nullptr;
    QVERIFY(attributes);
    auto cached = core::Document::parse(core::encodeValue(*attributes).value());
    const qint64 bytes = compactWanted ? 0 : fixture.files.front().expected.size();
    QVERIFY(cached && cached->replaceValue("filedownloaded","d10:downloadedli"+std::to_string(bytes)+"ei0eee"));
    if (compactWanted) { QVERIFY(cached->replaceValue("storetypes","l1:C1:Le")); }
    auto cachedRow = core::Document::parse("de");
    const auto rawHash = fixture.hash->bytes();
    QVERIFY(cachedRow && cachedRow->replaceValue("hash","20:"+std::string(
        reinterpret_cast<const char*>(rawHash.data()),rawHash.size())) &&
        cachedRow->replaceValue("size","i131072e") && cachedRow->replaceValue("fc","i2e") &&
        cachedRow->replaceValue("attributes",cached->serialize()));
    const auto cachePath = fixture.profile + QStringLiteral("/active/cache.dat");
    const auto cacheContents = "d5:statel"+cachedRow->serialize()+"ee";
    const auto cache = ::gzopen(cachePath.toUtf8().constData(),"wb");
    QVERIFY(cache);
    const auto written = ::gzwrite(cache,cacheContents.data(),static_cast<unsigned>(cacheContents.size()));
    QCOMPARE(::gzclose(cache),Z_OK);
    QCOMPARE(written,static_cast<int>(cacheContents.size()));
    const auto cacheBefore = test::read(cachePath);
    if (backup) { QVERIFY(QFile::rename(fixture.stateFile, fixture.stateFile + QStringLiteral(".bak"))); }

    const auto port = static_cast<quint16>(saveListener(fixture,false));
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),10000);
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge,&app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge,&app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(queued ? bridge.openNormal(fixture.native()) : bridge.open(fixture.native(),fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(),15000);
    if (queued) {
      const auto initial = qvariant_cast<ui::Presentation>(rows.first().at(0));
      QVERIFY(initial && initial->items.size() == 1);
      QCOMPARE(initial->items.front().providerAdmission,quint64{0});
      QCOMPARE(initial->items.front().assumedComplete,std::optional{true});
      QVERIFY(bridge.closeSession());
      QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,20000);
      return;
    }
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1,10000);
    const QByteArray basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto wire = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port,wire({})));
    QVERIFY(!token.isEmpty());
    const QByteArray session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto reply = exchange(port,wire(
        R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["uploadRatio","fileStats"]}})",session));
    const auto json = QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n")+4)).object();
    QCOMPARE(json.value("result").toString(),QStringLiteral("success"));
    const auto selected = json.value("arguments").toObject().value("torrents").toArray().first().toObject();
    QCOMPARE(selected.value("uploadRatio").toDouble(),compactWanted ? -1.0 : 0.25);
    const auto fileStats = selected.value("fileStats").toArray();
    QCOMPARE(fileStats.size(),qsizetype{2});
    QCOMPARE(fileStats.first().toObject().value("bytesCompleted").toInteger(),bytes);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,20000);
    QCOMPARE(test::read(fixture.stateFile),metadataBefore);
    QCOMPARE(test::read(cachePath),cacheBefore);
  }

  void moveVisibleQueueBatch_data() {
    QTest::addColumn<bool>("normal");
    QTest::newRow("ordinary-public") << true;
    QTest::newRow("isolated-unselected-overlay") << false;
  }

  void moveVisibleQueueBatch() {
    QFETCH(bool, normal);
    existing_controls_fixture::Profile fixture(true, false, false);
    const auto inventoryPath = fixture.path + QStringLiteral("/downloads.config");
    auto inventory = core::Document::parse(test::read(inventoryPath).toStdString());
    const auto* downloads = inventory ? inventory->find("downloads") : nullptr;
    QVERIFY(downloads && downloads->children.size() == 1);
    const auto firstRow = core::encodeValue(downloads->children.front()).value();
    const auto firstTorrent = test::read(fixture.state).toStdString();
    const auto payload = test::read(fixture.payload);
    const std::array ids{13, 11, 15};
    std::vector<core::TorrentHash> hashes;
    std::string entries = "l";
    for (std::size_t index = 0; index < ids.size(); ++index) {
      auto torrent = core::Document::parse(firstTorrent);
      const auto* originalInfo = torrent ? torrent->find("info") : nullptr;
      const auto* originalAttributes = torrent ? torrent->find("attributes") : nullptr;
      QVERIFY(originalInfo && originalAttributes);
      auto info = core::Document::parse(core::encodeValue(*originalInfo).value());
      auto attributes = core::Document::parse(core::encodeValue(*originalAttributes).value());
      const auto name = index ? "queue-" + std::to_string(index) + ".bin" : std::string("sample.bin");
      const auto encode = existing_controls_fixture::b;
      QVERIFY(info && info->replaceValue("name", encode(name)));
      const auto rawInfo = info->serialize();
      const auto digest = QCryptographicHash::hash(QByteArray::fromStdString(rawInfo), QCryptographicHash::Sha1);
      const auto hash = core::TorrentHash::parse(digest.toStdString());
      QVERIFY(hash);
      hashes.push_back(*hash);
      const auto state = fixture.path + "/active/" + QString::fromLatin1(digest.toHex().toUpper()) + ".dat";
      QVERIFY(attributes && attributes->replaceValue("Plugin.xmwebui.xmui.dl.id", "i" + std::to_string(ids[index]) + "e"));
      if (!normal && index == 1) { QVERIFY(attributes->replaceValue("networks","l6:Public3:I2Pe")); }
      libtorrent::entry resume;
      resume["data"]["valid"] = 1;
      resume["data"]["blocks"] = libtorrent::entry::dictionary_type{};
      auto pieces = std::string(fixture.original.size() / 16384, '\1');
      pieces.front() = '\0';
      resume["data"]["resume data"] = pieces;
      QVERIFY(torrent->replaceValue("info", rawInfo) && torrent->replaceValue("attributes", attributes->serialize()) &&
          torrent->replaceValue("resume", test::encoded(resume)));
      test::write(fixture.root.path() + "/data/" + QString::fromStdString(name), payload);
      test::write(state, QByteArray::fromStdString(torrent->serialize()));

      auto row = core::Document::parse(firstRow);
      QVERIFY(row && row->replaceValue("torrent_hash", encode(digest.toStdString())) &&
          row->replaceValue("torrent", encode(state.toStdString())) &&
          row->replaceValue("save_file", encode(name)) &&
          row->replaceValue("position", "i" + std::to_string(index + 1) + "e") &&
          row->replaceValue("state", "i0e"));
      entries += row->serialize();
    }
    QVERIFY(inventory->replaceValue("downloads", entries + "e"));
    test::write(inventoryPath, QByteArray::fromStdString(inventory->serialize()));

    const auto port = static_cast<quint16>(reserveRpcPort());
    const auto configPath = fixture.path + QStringLiteral("/biglybt.config");
    auto config = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(config);
    setListenerFields(*config, port, false);
    test::write(configPath, QByteArray::fromStdString(config->serialize()));

    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QTcpServer ownedPeer;
    if (normal) {
      QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    } else {
      QVERIFY(ownedPeer.listen(QHostAddress::LocalHost,0));
      QVERIFY(bridge.open(fixture.path.toStdString(),ownedPeer.serverPort()));
    }
    const auto queueReady = [&] {
      if (bridge.busy() || rows.isEmpty()) { return false; }
      const auto latest = qvariant_cast<ui::Presentation>(rows.last().at(0));
      const auto move = 1U << static_cast<unsigned>(core::DownloadAction::MoveTop);
      return latest && latest->items.size() == ids.size() &&
          std::ranges::all_of(latest->items, [move](const auto& row) { return row.providerAdmission && (row.actionMask & move); });
    };
    if (normal) {
      QTRY_VERIFY_WITH_TIMEOUT(queueReady(), 15000);
    } else {
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!rows.isEmpty(),15000);
    }
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const QByteArray basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto wire = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port, wire({})));
    QVERIFY(!token.isEmpty());
    const QByteArray session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto rpc = [&](const QByteArray& json) {
      const auto reply = exchange(port, wire(json, session));
      return QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object();
    };
    using Positions = std::map<int,int>;
    const auto positions = [&] {
      const auto reply = rpc(R"({"method":"torrent-get","arguments":{"fields":["id","queuePosition"]}})");
      Positions result;
      for (const auto& entry : reply.value("arguments").toObject().value("torrents").toArray()) {
        const auto row = entry.toObject();
        result.emplace(row.value("id").toInt(), row.value("queuePosition").toInt());
      }
      return result;
    };
    const auto move = [&](const QByteArray& json) { return rpc(json).value("result").toString(); };
    if (!normal) {
      const auto before=test::read(inventoryPath);
      const auto denied=move(R"({"method":"queue-move-down","arguments":{"ids":[13]}})");
      QCOMPARE(denied,QStringLiteral("A current ordinary Public download queue is required"));
      QVERIFY(bridge.closeSession());
      QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,20000);
      QCOMPARE(test::read(inventoryPath),before);
      return;
    }
    QCOMPARE(positions(), (Positions{{13,1},{11,2},{15,3}}));
    QCOMPARE(move(R"({"method":"queue-move-top","arguments":{"ids":[15,11]}})"), QStringLiteral("success"));
    QCOMPARE(positions(), (Positions{{11,1},{15,2},{13,3}}));
    QCOMPARE(move(R"({"method":"queue-move-down","arguments":{"ids":[15,11]}})"), QStringLiteral("success"));
    QCOMPARE(positions(), (Positions{{13,1},{11,2},{15,3}}));
    QCOMPARE(move(R"({"method":"queue-move-bottom","arguments":{"ids":[13,11]}})"), QStringLiteral("success"));
    QCOMPARE(positions(), (Positions{{15,1},{11,2},{13,3}}));
    const auto up = rpc(R"({"jsonrpc":"2.0","id":8,"method":"queue_move_up","params":{"ids":[13,11]}})");
    QCOMPARE(up.value("id").toInt(), 8);
    QCOMPARE(up.value("result"), QJsonValue(QJsonObject{}));
    QCOMPARE(positions(), (Positions{{11,1},{13,2},{15,3}}));

    const auto committed = test::read(inventoryPath);
    auto changed = core::Document::parse(committed.toStdString());
    const auto* currentRows = changed ? changed->find("downloads") : nullptr;
    QVERIFY(currentRows && currentRows->children.size() == ids.size());
    std::string modifiedRows = "l";
    for (std::size_t index = 0; index < ids.size(); ++index) {
      auto modified = core::Document::parse(core::encodeValue(currentRows->children[index]).value());
      QVERIFY(modified);
      if (index == 0) { QVERIFY(modified->replaceValue("file_priorities","li0ee")); }
      modifiedRows += modified->serialize();
    }
    QVERIFY(changed->replaceValue("downloads",modifiedRows + "e"));
    const auto mismatched = QByteArray::fromStdString(changed->serialize());
    test::write(inventoryPath,mismatched);
    const auto stale = move(R"({"method":"queue-move-up","arguments":{"ids":[13]}})");
    const auto after = test::read(inventoryPath);
    test::write(inventoryPath,committed);
    QVERIFY2(stale.contains("Current selected-file policy"),qPrintable(stale));
    QCOMPARE(after,mismatched);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
    QCOMPARE(test::read(fixture.payload), payload);
    const auto saved = core::Document::parse(test::read(inventoryPath).toStdString());
    QVERIFY(saved);
    const auto library = core::readLibrary(*saved);
    QVERIFY(library && library->downloads.size() == hashes.size());
    const Positions expected{{11,1},{13,2},{15,3}};
    for (std::size_t index = 0; index < ids.size(); ++index) {
      const auto row = std::ranges::find_if(library->downloads,
          [&](const auto& item) { return item.hash == hashes[index]; });
      QVERIFY(row != library->downloads.end());
      QCOMPARE(row->position, std::optional<std::int64_t>{expected.at(ids[index])});
    }
  }

  void verifySelectedTorrent_data() {
    QTest::addColumn<bool>("viewOnly");
    QTest::addColumn<bool>("paused");
    QTest::newRow("full-transmission-corrupt-stopped") << false << false;
    QTest::newRow("full-jsonrpc2-corrupt-paused") << false << true;
    QTest::newRow("view-transmission-denied") << true << false;
  }

  void reportsCurrentProgressAndOriginalSeedingRatio() {
    test::OwnedEngineFixture fixture(false);
    saveId(fixture, 37);
    saveListener(fixture, false);
    auto savedState = core::Document::parse(test::read(fixture.stateFile).toStdString());
    QVERIFY(savedState && savedState->find("attributes"));
    auto activityAttributes = core::Document::parse(core::encodeValue(*savedState->find("attributes")).value());
    auto activityParameters = core::Document::parse(activityAttributes && activityAttributes->find("parameters")
        ? core::encodeValue(*activityAttributes->find("parameters")).value() : "de");
    QVERIFY(activityAttributes && activityParameters &&
        activityParameters->replaceValue("stats.download.last.active.time", "i99000e") &&
        activityAttributes->replaceValue("parameters", activityParameters->serialize()) &&
        savedState->replaceValue("attributes", activityAttributes->serialize()));
    test::write(fixture.stateFile, QByteArray::fromStdString(savedState->serialize()));
    const auto lease = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(lease && fixture.hash);
    auto presentation = std::make_shared<ui::LibraryPresentation>();
    presentation->revision = 1;
    auto& row = presentation->items.emplace_back();
    row.hash = QString::fromStdString(fixture.hash->hex());
    row.providerAdmission = 41;
    row.publicActivity = core::QueueTorrentState::Checking;
    engine::ManagedDownloadStatus sample{*fixture.hash};
    sample.retained = true;
    sample.admission = row.providerAdmission;
    sample.phase = engine::ManagedPhase::Checking;
    sample.checkingProgressPpm = 420587;
    bool requestedEta = false;
    bool peerActivityAvailable = true;
    bool currentPeerOwner = false;
    std::optional<bool> stoppedPublishFailure = false;
    engine::RpcPayloadActivity payloadActivity{0, -1, 100001};
    int activityQueries = 0;
    app::LocalRpcService rpc(*lease, "xmwebui", [&] { return presentation; }, {}, {}, {}, {},
        [&](bool sampleEta) { requestedEta = sampleEta; return std::vector{sample}; },
        [&](const core::TorrentHash& hash, std::uint64_t admission, std::size_t& remainingConnections)
            -> std::optional<engine::PeerTransferActivity> {
          currentPeerOwner = hash == *fixture.hash && admission == sample.admission && remainingConnections > 0;
          if (!peerActivityAvailable) { return std::nullopt; }
          return engine::PeerTransferActivity{2, 3, 1};
        }, {}, {}, {}, {}, {}, {}, [&](const core::TorrentHash& hash) -> std::optional<bool> {
          return hash == *fixture.hash ? stoppedPublishFailure : std::optional{false};
        }, {}, [&](const core::TorrentHash& hash, std::uint64_t admission)
            -> std::optional<engine::RpcPayloadActivity> {
          if (hash != *fixture.hash || admission != sample.admission) { return {}; }
          ++activityQueries;
          return payloadActivity;
        });
    auto credentials = plugins::rpc::HttpCredentials::fromBasic("generated-user", "generated-token");
    QVERIFY(credentials && rpc.start(0, std::move(*credentials)));
    const auto port = rpc.port();
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port, request({})));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto read = [&](const QJsonArray& fields = QJsonArray{"recheckProgress"}) {
      const QJsonObject arguments{{"ids", QJsonArray{37}}, {"fields", fields}};
      const auto json = QJsonDocument(QJsonObject{{"method", "torrent-get"}, {"arguments", arguments}})
          .toJson(QJsonDocument::Compact);
      const auto wire = exchange(port, request(json, session));
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto onlyProgress = [](const auto& reply) {
      return reply.value("arguments").toObject().value("torrents").toArray().first().toObject().value("recheckProgress");
    };
    QCOMPARE(onlyProgress(read()), QJsonValue(0.42));
    QVERIFY(!requestedEta);
    const auto desiredAvailability = [&] {
      return read(QJsonArray{"desiredAvailable"}).value("arguments").toObject().value("torrents");
    };
    const QJsonValue noMissingPieces(QJsonArray{QJsonObject{{"desiredAvailable", 0}}});
    sample.phase = engine::ManagedPhase::Allocating;
    sample.allocationMode = core::TorrentAllocationMode::Paused;
    QCOMPARE(desiredAvailability(), noMissingPieces);
    sample.allocationMode = core::TorrentAllocationMode::None;
    sample.phase = engine::ManagedPhase::Seeding;
    sample.totalPieces = 2000001;
    sample.complete = true;
    QCOMPARE(desiredAvailability(), noMissingPieces);
    sample.totalPieces = 0;
    sample.complete = false;
    sample.phase = engine::ManagedPhase::Checking;
    row.restoredBadPayload = ui::RestoredTorrentBadPayload{5, 32768};
    sample.originalPieceLength = 16384;
    sample.phase = engine::ManagedPhase::Allocating;
    sample.allocationMode = core::TorrentAllocationMode::Paused;
    QCOMPARE(read(QJsonArray{"corruptEver", "startDate"}).value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"corruptEver", 7}, {"startDate", 0}}}));
    sample.allocationMode = core::TorrentAllocationMode::None;
    sample.phase = engine::ManagedPhase::Downloading;
    sample.rpcStartWallMillis = 1700000123999;
    sample.discardedBytes = 0;
    sample.hashFailedBytes = 16384;
    const auto currentStart = [&] {
      return read(QJsonArray{"startDate"}).value("arguments").toObject().value("torrents");
    };
    const QJsonValue started(QJsonArray{QJsonObject{{"startDate", 1700000123}}});
    QCOMPARE(currentStart(), started);
    sample.phase = engine::ManagedPhase::Queued;
    QCOMPARE(currentStart(), started);
    sample.phase = engine::ManagedPhase::Stopping;
    QCOMPARE(currentStart(), started);
    QCOMPARE(read(QJsonArray{"corruptEver"}).value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"corruptEver", 8}}}));
    sample.rpcStartWallMillis = 0;
    QCOMPARE(currentStart(), QJsonValue(QJsonArray{QJsonObject{{"startDate", 0}}}));
    sample.rpcStartWallMillis.reset();
    QVERIFY(read(QJsonArray{"startDate"}).value("result").toString().contains("start time is unavailable"));
    sample.phase = engine::ManagedPhase::Checking;
    const QJsonArray stalledField{"isStalled"};
    const auto stalled = [&] {
      return read(stalledField).value("arguments").toObject().value("torrents").toArray().first().toObject().value("isStalled");
    };
    QCOMPARE(stalled(), QJsonValue(false));
    sample.failure = storage::Error{storage::ErrorCode::Io, "Owned test disk error"};
    QCOMPARE(read(QJsonArray{"error", "errorString"}).value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"error", 3}, {"errorString", "Owned test disk error"}}}));
    const auto activity = [&] {
      return read(QJsonArray{"activityDate", "activityDateRelative"}).value("arguments").toObject().value("torrents");
    };
    const auto activityRows = [](int absolute, int relative) {
      return QJsonValue(QJsonArray{QJsonObject{{"activityDate", absolute}, {"activityDateRelative", relative}}});
    };
    QCOMPARE(activity(), activityRows(99, 99));
    sample.rpcLatestStopMillis = 101999;
    QCOMPARE(activity(), activityRows(101, 101));
    sample.rpcLatestStopMillis.reset();
    QCOMPARE(activityQueries, 0);
    sample.failure.reset();
    sample.phase = engine::ManagedPhase::Downloading;
    QCOMPARE(activity(), activityRows(100, 0));
    payloadActivity = {1, -1, 101001};
    QCOMPARE(activity(), activityRows(100, -1));
    QCOMPARE(activityQueries, 2);
    payloadActivity = {-1, -1, 102010, true, 101999};
    QCOMPARE(activity(), activityRows(101, 101));
    QCOMPARE(activityQueries, 3);
    sample.phase = engine::ManagedPhase::Paused;
    sample.manuallyPaused = true;
    sample.rpcLatestStopMillis = 102999;
    QCOMPARE(activity(), activityRows(102, 102));
    QCOMPARE(activityQueries, 3);
    sample.manuallyPaused = false;
    sample.rpcLatestStopMillis.reset();
    sample.phase = engine::ManagedPhase::Checking;
    const QJsonArray peerTransferFields{"peersGettingFromUs", "peersSendingToUs", "webseedsSendingToUs"};
    const auto peerTransfers = [&] {
      return read(peerTransferFields).value("arguments").toObject().value("torrents");
    };
    QCOMPARE(peerTransfers(), QJsonValue(QJsonArray{QJsonObject{
        {"peersGettingFromUs", 0}, {"peersSendingToUs", 0}, {"webseedsSendingToUs", 0}}}));
    QVERIFY(!currentPeerOwner);
    sample.phase = engine::ManagedPhase::Stopping;
    row.publicActivity = core::QueueTorrentState::Stopping;
    QCOMPARE(onlyProgress(read()), QJsonValue(1.0));
    ++sample.admission;
    QVERIFY(read().value("result").toString().contains("progress observation is unavailable"));

    sample.admission = row.providerAdmission;
    sample.phase = engine::ManagedPhase::Downloading;
    row.publicActivity = core::QueueTorrentState::Downloading;
    QVERIFY(read(stalledField).value("result").toString().contains("stalled state is unavailable"));
    sample.stalled = true;
    QCOMPARE(stalled(), QJsonValue(true));
    sample.stalled = false;
    QCOMPARE(stalled(), QJsonValue(false));
    QCOMPARE(peerTransfers(), QJsonValue(QJsonArray{QJsonObject{
        {"peersGettingFromUs", 2}, {"peersSendingToUs", 3}, {"webseedsSendingToUs", 1}}}));
    QVERIFY(currentPeerOwner);
    peerActivityAvailable = false;
    QVERIFY(read(peerTransferFields).value("result").toString().contains("peer transfer activity is unavailable"));
    const auto readEta = [&] {
      return read(QJsonArray{"eta"}).value("arguments").toObject().value("torrents").toArray().first().toObject().value("eta");
    };
    QCOMPARE(readEta(), QJsonValue(-1));
    QVERIFY(requestedEta);
    sample.queueTargetStatistics = core::QueueTargetStatistics{.admission = sample.admission, .etaSeconds = 17};
    QCOMPARE(readEta(), QJsonValue(17));
    sample.queueTargetStatistics->etaSeconds = core::SourceEtaInfinity;
    QCOMPARE(readEta(), QJsonValue(qint64{core::SourceEtaInfinity}));
    sample.queueTargetStatistics->etaSeconds = 315360000000LL;
    QCOMPARE(readEta(), QJsonValue(-2));
    ++sample.queueTargetStatistics->admission;
    QCOMPARE(readEta(), QJsonValue(-1));

    sample.retained = false;
    row.providerAdmission = 0;
    row.publicActivity = core::QueueTorrentState::Queued;
    row.rpcFailedScrape = true;
    const QJsonArray errorRequest{"error", "errorString"};
    QVERIFY(read(errorRequest).value("result").toString().contains("tracker error observation is unavailable"));
    row.rpcFailedScrape = false;
    row.publicActivity = core::QueueTorrentState::Stopped;
    stoppedPublishFailure = true;
    QVERIFY(read(errorRequest).value("result").toString().contains("tracker error observation is unavailable"));
    stoppedPublishFailure.reset();
    QVERIFY(read(errorRequest).value("result").toString().contains("tracker error observation is unavailable"));
    stoppedPublishFailure = false;
    QCOMPARE(read(errorRequest).value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"error", 0}, {"errorString", ""}}}));

    const auto configurationPath = fixture.profile + QStringLiteral("/biglybt.config");
    auto config = core::Document::parse(test::read(configurationPath).toStdString());
    QVERIFY(config);
    const std::array<std::pair<const char*, QJsonValue>, 13> ratios{{
        {"4:1.5f", 1.5}, {"0:", 0.0}, {"8:0x1.8p0D", 1.5}, {"6:0x-1p0", 0.0}, {"7:-0x1p-1", -0.5},
        {"6:broken", 0.0}, {"4:1e39", QJsonValue::Null}, {"8:Infinity", QJsonValue::Null},
        {"3:NaN", QJsonValue::Null}, {"4:NaNf", 0.0}, {"7:1e-5000", 0.0},
        {"8:0x1p-149", 1.4e-45}, {"i2147483648e", 2.1474836e9}}};
    for (const auto& [encoded, expected] : ratios) {
      QVERIFY(config->replaceValue("Stop Ratio", encoded));
      test::write(configurationPath, QByteArray::fromStdString(config->serialize()));
      QCOMPARE(read(QJsonArray{"id", "seedRatioLimit"}).value("arguments").toObject().value("torrents"),
          QJsonValue(QJsonArray{QJsonObject{{"id", 37}, {"seedRatioLimit", expected}}}));
    }
  }

  void scalarMetadataIgnoresTheFileReplyLimit() {
    QTemporaryDir area;
    QVERIFY(area.isValid());
    constexpr int FileCount = 10001;
    lt::entry::list_type files;
    files.reserve(FileCount);
    for (int index = 0; index < FileCount; ++index) {
      lt::entry file(lt::entry::dictionary_type{});
      file["length"] = 1;
      file["path"] = lt::entry::list_type{lt::entry("data-" + std::to_string(index))};
      files.push_back(std::move(file));
    }
    lt::entry torrent(lt::entry::dictionary_type{});
    auto& info = torrent["info"];
    info["name"] = "large-file-census";
    info["files"] = std::move(files);
    info["piece length"] = 16384;
    info["pieces"] = QCryptographicHash::hash(QByteArray(FileCount, 'x'), QCryptographicHash::Sha1).toStdString();
    const auto hash = QCryptographicHash::hash(QByteArray::fromStdString(test::encoded(info)), QCryptographicHash::Sha1);
    const auto identity = core::TorrentHash::parse(hash.toStdString());
    QVERIFY(identity);
    const auto activeState = area.filePath(QStringLiteral("active/") + QString::fromStdString(identity->hex()) + ".dat");
    test::write(activeState, QByteArray::fromStdString(test::encoded(torrent)));

    lt::entry download(lt::entry::dictionary_type{});
    download["torrent_hash"] = hash.toStdString();
    download["torrent"] = activeState.toStdString();
    download["save_dir"] = area.path().toStdString();
    download["save_file"] = "large-file-census";
    download["state"] = 70;
    download["persistent"] = 1;
    lt::entry downloads(lt::entry::dictionary_type{});
    downloads["downloads"] = lt::entry::list_type{download};
    test::write(area.filePath("downloads.config"), QByteArray::fromStdString(test::encoded(downloads)));
    auto lease = storage::ProfileLease::acquire(area.path().toStdString());
    QVERIFY(lease);
    const auto scalar = engine::queryTorrent(*lease, *identity, {.fileMetadata = true});
    QVERIFY2(scalar, scalar ? "" : scalar.error().message.c_str());
    QCOMPARE(scalar->pieceLength, 16384);
    QCOMPARE(scalar->files, FileCount);
    const auto bounded = engine::queryTorrent(*lease, *identity, {.fileRowsLimit = 10000, .fileMetadata = true});
    QVERIFY(!bounded && bounded.error().message.find("RPC row bound") != std::string::npos);

    info["hash-override"] = std::string(20, 'A');
    const auto newHash = QCryptographicHash::hash(QByteArray::fromStdString(test::encoded(info)), QCryptographicHash::Sha1);
    const auto overriddenKey = core::TorrentHash::parse(newHash.toStdString());
    QVERIFY(overriddenKey && newHash != QByteArray(20, 'A'));
    const auto overriddenState = area.filePath(QStringLiteral("active/") + QString::fromStdString(overriddenKey->hex()) + ".dat");
    test::write(overriddenState, QByteArray::fromStdString(test::encoded(torrent)));
    download["torrent_hash"] = newHash.toStdString();
    download["torrent"] = overriddenState.toStdString();
    downloads["downloads"] = lt::entry::list_type{download};
    test::write(area.filePath("downloads.config"), QByteArray::fromStdString(test::encoded(downloads)));
    const auto overridden = engine::queryTorrent(*lease, *overriddenKey, {.fileMetadata = true});
    QVERIFY(!overridden && overridden.error().message.find("hash override") != std::string::npos);
  }

  void reportsPieceLengthForV2SelectedHybrid() {
    QTemporaryDir area;
    QVERIFY(area.isValid());
    const auto fixture = test::prepareVersionedVerifiedSeedCase(
        area.filePath(QStringLiteral("hybrid")), QStringLiteral("hybrid-v2"));
    auto lease = storage::ProfileLease::acquire(fixture.profile.toStdString());
    QVERIFY(lease);
    const auto imported = test::importVerifiedSeedCase(*lease, fixture);
    QVERIFY2(imported, imported ? "" : imported.error().message.c_str());
    QCOMPARE(*imported, fixture.hash);
    const auto details = engine::queryTorrent(*lease, fixture.hash);
    QVERIFY2(details, details ? "" : details.error().message.c_str());
    QCOMPARE(details->pieceLength, 16384);
  }

  void verifySelectedTorrent() {
    QFETCH(bool, viewOnly);
    QFETCH(bool, paused);
    using existing_controls_fixture::Profile;
    Profile fixture(true, false, paused);
    const auto payloadBefore = test::read(fixture.payload);
    const auto stateBefore = test::read(fixture.state);
    auto metadata = core::Document::parse(stateBefore.toStdString());
    const auto* attributes = metadata ? metadata->find("attributes") : nullptr;
    QVERIFY(attributes);
    auto savedAttributes = core::Document::parse(
        stateBefore.mid(attributes->begin, attributes->end - attributes->begin).toStdString());
    QVERIFY(savedAttributes && savedAttributes->replaceValue("Plugin.xmwebui.xmui.dl.id", "i37e") &&
        metadata->replaceValue("attributes", savedAttributes->serialize()));
    const auto recheckMetadata = metadata->serialize();
    const auto encoded = existing_controls_fixture::b;
    const std::string firstTracker = "http://127.0.0.1:1/first";
    const std::string secondTracker = "http://127.0.0.1:1/second";
    const std::string primaryTracker = "http://127.0.0.1:1/primary";
    const std::string unicodeTracker = "http://127.0.0.1:1/\xc3\xa9";
    QVERIFY(metadata->replaceValue("announce", encoded(primaryTracker)) &&
        metadata->replaceValue("announce-list", "ll" + encoded(firstTracker) +
            encoded("http://127.0.0.1:1/fallback") + "e" + encoded("127.0.0.1:1/flat-saved") +
            "l" + encoded("dht://owned/announce") + "ell" + encoded("http://127.0.0.1:1/nested-fallback") +
            "e" + encoded("http://127.0.0.1:bad/invalid") + encoded("http://[invalid]/announce") +
            encoded(secondTracker) + "ell" + encoded(unicodeTracker) + "eee"));
    test::write(fixture.state, QByteArray::fromStdString(metadata->serialize()));

    const auto configuredPort = reserveRpcPort();
    const auto configPath = fixture.path + QStringLiteral("/biglybt.config");
    auto config = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(config);
    setListenerFields(*config, configuredPort, viewOnly);
    if (!viewOnly) { QVERIFY(config->replaceValue("Stop Ratio", paused ? "i2e" : "7:1.23456")); }
    test::write(configPath, QByteArray::fromStdString(config->serialize()));

    const auto downloadPath = fixture.path + QStringLiteral("/downloads.config");
    const auto downloadBytes = test::read(downloadPath);
    auto inventory = core::Document::parse(downloadBytes.toStdString());
    const auto* downloads = inventory ? inventory->find("downloads") : nullptr;
    QVERIFY(downloads && downloads->children.size() == 1);
    const auto& item = downloads->children.front();
    auto savedDownload = core::Document::parse(downloadBytes.mid(item.begin, item.end - item.begin).toStdString());
    QVERIFY(savedDownload && savedDownload->replaceValue("discarded", "i5e") &&
        savedDownload->replaceValue("hashfailbytes", "i32768e"));
    if (viewOnly) { QVERIFY(savedDownload->replaceValue("BiglyBTC.transferTotalsLost", "i1e")); }
    QVERIFY(inventory->replaceValue("downloads", "l" + savedDownload->serialize() + "e"));
    test::write(downloadPath, QByteArray::fromStdString(inventory->serialize()));

    const auto archivePath = fixture.path + QStringLiteral("/dlarchive.config");
    const std::string archivedTracker = "http://127.0.0.1:1/archived";
    test::write(archivePath, QByteArray("d5:stubsld4:attrd25:Plugin.xmwebui.xmui.dl.idi25ee5:files3:bad4:hash20:") +
        QByteArray(20, 'x') + "4:name8:Archived2:tr" + QByteArray::fromStdString(encoded(archivedTracker)) +
        "ed4:attrd25:Plugin.xmwebui.xmui.dl.idi26ee5:filesld4:file14:archive-sample3:leni-10eee4:hash20:" +
        QByteArray(20, 'y') + "4:name8:Archivedeee");
    const auto archiveBefore = test::read(archivePath);
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QSignalSpy progress(&bridge, &app::SessionBridge::recheckReady);
    QVERIFY(bridge.openNormal(fixture.path.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.empty(), 15000);
    const auto directory = viewOnly ? "generated-xmwebui" : "xmwebui";
    QVERIFY(bridge.startSavedLocalRpc(directory));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const auto port = static_cast<quint16>(listening.last().at(1).toUInt());
    QCOMPARE(int(port), configuredPort);
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}, bool authenticate = true) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + (authenticate ? basic : QByteArray{}) + session + "Content-Length: " +
          QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const QByteArray verify = R"({"method":"torrent-verify","arguments":{"ids":[37]}})";
    QVERIFY(exchange(port, request(verify, {}, false)).startsWith("HTTP/1.1 401 "));
    const auto id = sessionId(exchange(port, request({})));
    QVERIFY(!id.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + id + "\r\n";
    const auto send = [&](const QByteArray& json) {
      const auto response = exchange(port, request(json, session));
      return QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto stoppedInspection = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["startDate","corruptEver"]}})");
    QCOMPARE(stoppedInspection.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"startDate", 0}, {"corruptEver", 7}}}));
    const QJsonObject savedFile{{"bytesCompleted", 0}, {"length", 65536}, {"name", "sample.bin"}, {"hc", "CFnzC1uhbS"}};
    const auto savedFiles = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["files"]}})");
    QCOMPARE(savedFiles.value("result"), QJsonValue("success"));
    QCOMPARE(savedFiles.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"files", QJsonArray{savedFile}}}}));
    const auto inventoryPath = fixture.path + QStringLiteral("/downloads.config");
    const auto unmodifiedInventory = test::read(inventoryPath);
    auto priorityInventory = core::Document::parse(unmodifiedInventory.toStdString());
    const auto* priorityRows = priorityInventory ? priorityInventory->find("downloads") : nullptr;
    QVERIFY(priorityRows && priorityRows->children.size() == 1);
    auto lowPriority = core::Document::parse(core::encodeValue(priorityRows->children.front()).value());
    QVERIFY(lowPriority && lowPriority->replaceValue("file_priorities", "li-2ee") &&
        priorityInventory->replaceValue("downloads", "l" + lowPriority->serialize() + "e"));
    test::write(inventoryPath, QByteArray::fromStdString(priorityInventory->serialize()));
    const auto priority1 = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["files"],"file-fields":["priority"]}})");
    const auto priority2 = send(R"({"jsonrpc":"2.0","id":80,"method":"torrent_get","params":{"ids":[37],"fields":["files"],"file_fields":["priority"]}})");
    const QJsonObject expectedPriority{{"index", 0}, {"priority", -1}, {"hc", "q+dOgjK"}};
    const QJsonValue priorityTorrents(QJsonArray{QJsonObject{{"files", QJsonArray{expectedPriority}}}});
    QCOMPARE(priority1.value("arguments").toObject().value("torrents"), priorityTorrents);
    QCOMPARE(priority2.value("result").toObject().value("torrents"), priorityTorrents);
    test::write(inventoryPath, unmodifiedInventory);
    const QJsonObject secondDialectFile{{"bytes_completed", 0}, {"length", 65536}, {"name", "sample.bin"}, {"hc", "DRLTbXvovb"}};
    const auto files2 = send(R"({"jsonrpc":"2.0","id":78,"method":"torrent_get","params":{"ids":[37],"fields":["files"]}})");
    QCOMPARE(files2.value("result").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"files", QJsonArray{secondDialectFile}}}}));
    const QJsonObject wantedBytes{{"bytes_completed", 0}, {"bytesCompleted", 0}, {"index", 0}, {"hc", "CF9OxNWnh3"}};
    const auto filteredFiles = send(R"({"jsonrpc":"2.0","id":82,"method":"torrent_get","params":{"ids":[37],"fields":["files"],"file_fields":["bytes_completed"]}})");
    QCOMPARE(filteredFiles.value("result").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"files", QJsonArray{wantedBytes}}}}));
    const auto camelCaseFiles = send(R"({"jsonrpc":"2.0","id":83,"method":"torrent_get","params":{"ids":[37],"fields":["files"],"file_fields":["bytesCompleted"]}})");
    QCOMPARE(camelCaseFiles.value("result").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"files", QJsonArray{wantedBytes}}}}));
    if (!viewOnly) {
      const QJsonObject archivedFile{{"bytesCompleted", 0}, {"index", 0}, {"length", 10},
          {"name", "archive-sample"}, {"hc", "-nqzANsXSbk"}};
      const auto archivedFiles = send(R"({"method":"torrent-get","arguments":{"ids":[26],"fields":["files"]}})");
      QCOMPARE(archivedFiles.value("arguments").toObject().value("torrents"),
          QJsonValue(QJsonArray{QJsonObject{{"files", QJsonArray{archivedFile}}}}));
      const auto invalidArchive = send(R"({"method":"torrent-get","arguments":{"ids":[25],"fields":["files"]}})");
      QVERIFY(invalidArchive.value("result").toString().contains("archived file list is unavailable"));
    }
    const auto trackerRow = [](int id, const QJsonValue& name) {
      return QJsonObject{{"id", id}, {"announce", name}, {"scrape", name}, {"tier", 0}};
    };
    const auto stoppedTrackers = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers"]}})");
    const QJsonArray expectedTrackers{trackerRow(1, QString::fromStdString(firstTracker)),
        trackerRow(2, "http://127.0.0.1:1/flat-saved"), trackerRow(3, QString::fromStdString(secondTracker)),
        trackerRow(4, QString::fromStdString(unicodeTracker)), trackerRow(5, QString::fromStdString(primaryTracker)),
        trackerRow(PeerCacheTrackerId, "Peer cache"), trackerRow(HttpSeedTrackerId, ""),
        trackerRow(PexTrackerId, ""), trackerRow(IncomingTrackerId, "")};
    QCOMPARE(stoppedTrackers.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"trackers", expectedTrackers}}}));
    if (!paused) {
      const auto stoppedStats = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackerStats"]}})");
      QCOMPARE(stoppedStats.value("result"), QJsonValue("success"));
      const auto stats = stoppedStats.value("arguments").toObject().value("torrents").toArray()
          .at(0).toObject().value("trackerStats").toArray();
      QVERIFY(!stats.isEmpty());
      const auto first = stats.at(0).toObject();
      QCOMPARE(first.value("id"), expectedTrackers.at(0).toObject().value("id"));
      QCOMPARE(first.value("announce"), QJsonValue(QString::fromStdString(firstTracker)));
      QCOMPARE(first.value("host"), QJsonValue("127.0.0.1"));
      QCOMPARE(first.value("hasAnnounced"), QJsonValue(true));
      QCOMPARE(first.value("hasScraped"), QJsonValue(false));
      QCOMPARE(first.value("announceState"), QJsonValue(0));
      QCOMPARE(first.value("lastAnnouncePeerCount"), QJsonValue(-1));
      QCOMPARE(first.value("lastAnnounceTime"), QJsonValue(0));
      QCOMPARE(first.value("nextAnnounceTime"), QJsonValue(0));
      const auto emptySeeds = stats.at(6).toObject();
      QCOMPARE(emptySeeds.value("id"), QJsonValue(HttpSeedTrackerId));
      QCOMPARE(emptySeeds.value("announce"), QJsonValue(""));
      QCOMPARE(emptySeeds.value("host"), QJsonValue("HTTP Seeds"));
      QCOMPARE(emptySeeds.value("seederCount"), QJsonValue(-1));
    }
    const auto cachePath = fixture.path + QStringLiteral("/active/cache.dat");
    const auto cachedPrimary = "http://127.0.0.1:1/cache-primary";
    const auto hashBytes = fixture.hash.bytes();
    const auto rawHash = std::string_view(reinterpret_cast<const char*>(hashBytes.data()), hashBytes.size());
    const auto writeCache = [&](const std::string& groups, const char* primary = nullptr, bool metadataOnly = false) {
      const std::string attributes = metadataOnly ? "10:attributesd25:Plugin.xmwebui.xmui.dl.idi37e5:flagsi528e25:magnet.torrent.downloadedi16384e19:magnet.torrent.sizei65536ee" : "";
      const auto cache = "d5:stateld2:ag" + groups + attributes + "2:au" + encoded(primary ? primary : cachedPrimary) +
          "4:hash" + encoded(std::string(rawHash)) + "eee";
      const auto file = ::gzopen(cachePath.toUtf8().constData(), "wb");
      if (!file) { return false; }
      const auto written = ::gzwrite(file, cache.data(), static_cast<unsigned>(cache.size()));
      const auto closed = ::gzclose(file);
      return written == static_cast<int>(cache.size()) && closed == Z_OK;
    };
    QVERIFY(writeCache("ll" + encoded("http://127.0.0.1:1/cached-group") + "ee"));
    const auto cachedTrackers = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers"]}})");
    const QJsonArray expectedCached{trackerRow(1, "http://127.0.0.1:1/cached-group"),
        trackerRow(PeerCacheTrackerId, "Peer cache"), trackerRow(HttpSeedTrackerId, ""),
        trackerRow(PexTrackerId, ""), trackerRow(IncomingTrackerId, "")};
    QCOMPARE(cachedTrackers.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"trackers", expectedCached}}}));
    for (const auto& malformed : {"l" + encoded("http://127.0.0.1:1/flat-cached") + "e",
        "ll" + encoded("http://127.0.0.1:bad/cached-group") + "ee",
        "ll" + encoded("http://[invalid]/cached-group") + "ee"}) {
      QVERIFY(writeCache(malformed));
      const auto fallbackTrackers = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers"]}})");
      QCOMPARE(fallbackTrackers.value("arguments").toObject().value("torrents"),
          QJsonValue(QJsonArray{QJsonObject{{"trackers", expectedTrackers}}}));
    }
    QVERIFY(writeCache("ll" + encoded("http://127.0.0.1:1/" + std::string(2049, 'z')) + "ee"));
    const auto boundedTrackers = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers"]}})");
    QVERIFY(boundedTrackers.value("result").toString().contains("tracker metadata is unavailable"));
    QVERIFY(writeCache("l" + encoded("http://127.0.0.1:1/flat-cached") + "e"));
    const auto savedMetadata = metadata->serialize();
    QVERIFY(metadata->replaceValue("announce-list", "3:bad"));
    test::write(fixture.state, QByteArray::fromStdString(metadata->serialize()));
    const auto primaryOnly = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers"]}})");
    QCOMPARE(primaryOnly.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"trackers", QJsonArray{
            trackerRow(1, QString::fromStdString(primaryTracker)), trackerRow(PeerCacheTrackerId, "Peer cache"),
            trackerRow(HttpSeedTrackerId, ""),
            trackerRow(PexTrackerId, ""), trackerRow(IncomingTrackerId, "")}}}}));
    QVERIFY(writeCache("le", "invalid cached primary"));
    QVERIFY(metadata->replaceValue("announce", encoded("127.0.0.1:1/primary")));
    test::write(fixture.state, QByteArray::fromStdString(metadata->serialize()));
    const auto recoveredPrimary = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["trackers"]}})");
    QCOMPARE(recoveredPrimary.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"trackers", QJsonArray{
            trackerRow(1, QString::fromStdString(primaryTracker)), trackerRow(PeerCacheTrackerId, "Peer cache"),
            trackerRow(HttpSeedTrackerId, ""),
            trackerRow(PexTrackerId, ""), trackerRow(IncomingTrackerId, "")}}}}));
    test::write(fixture.state, QByteArray::fromStdString(savedMetadata));
    QVERIFY(writeCache("le", nullptr, true));
    const auto downloadsPath = fixture.path + QStringLiteral("/downloads.config");
    const auto savedDownloads = test::read(downloadsPath);
    auto staleInventory = core::Document::parse(savedDownloads.toStdString());
    const auto* downloadRows = staleInventory ? staleInventory->find("downloads") : nullptr;
    QVERIFY(downloadRows && downloadRows->children.size() == 1);
    auto download = core::Document::parse(core::encodeValue(downloadRows->children.front()).value());
    QVERIFY(download && download->replaceValue("file_priorities_c", "d1:13:0-9e") &&
        staleInventory->replaceValue("downloads", "l" + download->serialize() + "e"));
    test::write(downloadsPath, QByteArray::fromStdString(staleInventory->serialize()));
    auto placeholder = core::Document::parse(savedMetadata);
    const auto* placeholderInfo = placeholder ? placeholder->find("info") : nullptr;
    QVERIFY(placeholderInfo);
    auto overriddenInfo = core::Document::parse(core::encodeValue(*placeholderInfo).value());
    QVERIFY(overriddenInfo && overriddenInfo->replaceValue("hash-override", encoded(std::string(rawHash))) &&
        placeholder->replaceValue("info", overriddenInfo->serialize()));
    test::write(fixture.state, QByteArray::fromStdString(placeholder->serialize()));
    const auto cachedMetadataFiles = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["files","fileStats","file-count","metadataPercentComplete","totalSize","sizeWhenDone","leftUntilDone","percentDone"],"file-fields":["length"]}})");
    QCOMPARE(cachedMetadataFiles.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"files", QJsonArray{}}, {"fileStats", 0}, {"file-count", 0},
            {"metadataPercentComplete", 0.25}, {"totalSize", 65536}, {"sizeWhenDone", 65536},
            {"leftUntilDone", 49152}, {"percentDone", 0}}}));
    test::write(downloadsPath, savedDownloads);
    test::write(fixture.state, QByteArray::fromStdString(savedMetadata));
    QVERIFY(QFile::remove(cachePath));
    if (!viewOnly) {
      const auto archivedInspection = send(R"({"jsonrpc":"2.0","id":75,"method":"torrent_get","params":{"ids":[25],"fields":["start_date","corrupt_ever"]}})");
      QCOMPARE(archivedInspection.value("result").toObject().value("torrents"),
          QJsonValue(QJsonArray{QJsonObject{{"start_date", 0}, {"corrupt_ever", 0}}}));
      const auto legacy = send(R"({"method":"torrent-get","arguments":{"ids":[25,26],"fields":["trackers"]}})");
      const QJsonObject noTrackers{{"trackers", QJsonArray{}}};
      QCOMPARE(legacy.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{noTrackers, noTrackers}));
      const auto archived = send(R"({"jsonrpc":"2.0","id":79,"method":"torrent_get","params":{"ids":[25,26],"fields":["trackers"]}})");
      QCOMPARE(archived.value("result").toObject().value("torrents"),
          QJsonValue(QJsonArray{QJsonObject{{"trackers", QJsonArray{trackerRow(1, QString::fromStdString(archivedTracker))}}},
              QJsonObject{{"trackers", QJsonArray{trackerRow(1, QJsonValue::Null)}}}}));
      const auto statsLegacy = send(
          R"({"method":"torrent-get","arguments":{"ids":[25,26],"fields":["trackerStats"]}})");
      const QJsonObject noLegacyStats{{"trackerStats", QJsonArray{}}};
      QCOMPARE(statsLegacy.value("arguments").toObject().value("torrents"),
          QJsonValue(QJsonArray{noLegacyStats, noLegacyStats}));
      const auto statsRpc2 = send(
          R"({"jsonrpc":"2.0","id":81,"method":"torrent_get","params":{"ids":[25,26],"fields":["tracker_stats"]}})");
      const QJsonObject noRpc2Stats{{"tracker_stats", QJsonArray{}}};
      QCOMPARE(statsRpc2.value("result").toObject().value("torrents"),
          QJsonValue(QJsonArray{noRpc2Stats, noRpc2Stats}));
    }
    const auto stoppedFields = send(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["eta","isStalled","recheckProgress","seedRatioLimit","seedRatioMode"]}})");
    const auto ratioLimit = viewOnly ? 0.0 : paused ? 2.0 : 1.23456;
    QCOMPARE(stoppedFields.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"eta", -1}, {"isStalled", false}, {"recheckProgress", 1.0},
            {"seedRatioLimit", ratioLimit}, {"seedRatioMode", 0}}}));
    const auto archivedFields = send(R"({"jsonrpc":"2.0","id":78,"method":"torrent_get","params":{"ids":[25],"format":"table","fields":["error","error_string","eta","is_stalled","recheck_progress","seed_ratio_limit","seed_ratio_mode"]}})");
    const auto archiveRows = archivedFields.value("result").toObject().value("torrents").toArray();
    if (viewOnly) { QVERIFY(archiveRows.isEmpty()); }
    else { QCOMPARE(archiveRows, (QJsonArray{QJsonArray{"error", "error_string", "eta", "is_stalled", "recheck_progress", "seed_ratio_limit", "seed_ratio_mode"},
        QJsonArray{0, "", -1, false, 0.0, 1.0, 0}})); }
    const auto currentMap = [&]() -> QByteArray {
      const auto document = core::Document::parse(test::read(fixture.state).toStdString());
      const auto* resume = document ? document->find("resume") : nullptr;
      const auto* data = resume ? resume->find("data") : nullptr;
      const auto* bits = data ? data->find("resume data") : nullptr;
      if (!bits || bits->type != core::Node::Type::Bytes) { return {}; }
      return QByteArray(bits->bytes.data(), static_cast<qsizetype>(bits->bytes.size()));
    };
    QVERIFY(currentMap().isEmpty());
    if (viewOnly) {
      QVERIFY(exchange(port, request(verify, session)).startsWith("HTTP/1.1 403 "));
    } else {
      // The legacy tracker shapes above exercise RPC projection. Recheck uses
      // the valid torrent metadata that the payload fixture was created with.
      test::write(fixture.state, QByteArray::fromStdString(recheckMetadata));
      const auto missing = send(R"({"method":"torrent-verify","arguments":{}})");
      QVERIFY(missing.value("result").toString().contains("explicit torrent IDs"));
      const auto archived = send(R"({"method":"torrent-verify","arguments":{"ids":[25,37]}})");
      QVERIFY2(archived.value("result").toString().contains("archived torrent"),
          qPrintable(QJsonDocument(archived).toJson()));
      QVERIFY(currentMap().isEmpty());
      if (paused) {
        const auto result = send(R"({"jsonrpc":"2.0","method":"torrent_verify","id":77,"params":{"ids":[37]}})");
        QVERIFY(result.value("result").isObject());
        QCOMPARE(result.value("id"), QJsonValue(77));
      } else {
        QCOMPARE(send(verify).value("result"), QJsonValue("success"));
      }
      const QByteArray expected("\0\1\1\1", 4);
      QTRY_COMPARE_WITH_TIMEOUT(currentMap(), expected, 15000);
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
    QVERIFY(progress.empty());
    QCOMPARE(test::read(fixture.payload), payloadBefore);
    QCOMPARE(test::read(archivePath), archiveBefore);
    const auto lease = storage::ProfileLease::acquire(fixture.path.toStdString());
    QVERIFY(lease);
    const auto library = storage::readLibraryView(*lease);
    QVERIFY(library && library->items.size() == 1);
    QCOMPARE(library->items.front().saved.originalState, std::int64_t{70});
    QVERIFY(!library->items.front().saved.forceStart);
    QCOMPARE(library->pauses.size(), paused ? std::size_t{1} : std::size_t{0});
    if (paused) { QVERIFY(library->pauses.front().forceStart); }
    if (viewOnly) { QVERIFY(currentMap().isEmpty()); }
  }

  void repairSelectedStoppedDuplicate() {
    test::OwnedEngineFixture winner(false);
    test::OwnedEngineFixture successor(true);
    QVERIFY(winner.hash && successor.hash && winner.hash != successor.hash);
    saveId(winner, 37);
    saveId(successor, 37);
    const auto selectedState = winner.profile + QStringLiteral("/active/") +
        QString::fromStdString(successor.hash->hex()) + QStringLiteral(".dat");
    const auto winnerBefore = test::read(winner.stateFile);
    const auto successorBefore = test::read(successor.stateFile);
    test::write(selectedState, successorBefore);
    const auto rowFor = [&](const test::OwnedEngineFixture& fixture, int position, const QString& state) {
      const auto inventory = core::Document::parse(test::read(fixture.profile + "/downloads.config").toStdString());
      const auto* rows = inventory ? inventory->find("downloads") : nullptr;
      test::require(rows && rows->children.size() == 1, "Capture one generated original download");
      auto row = core::Document::parse(core::encodeValue(rows->children.front()).value());
      const auto file = state.toUtf8();
      test::require(row && row->replaceValue("state", "i70e") &&
          row->replaceValue("position", "i" + std::to_string(position) + "e") &&
          row->replaceValue("torrent", std::to_string(file.size()) + ':' + file.toStdString()),
          "Join one generated stopped download to the current original inventory");
      return row->serialize();
    };
    const auto inventory = "d9:downloads" "l" + rowFor(winner, 1, winner.stateFile) +
        rowFor(successor, 2, selectedState) + "ee";
    test::write(winner.profile + "/downloads.config", QByteArray::fromStdString(inventory));
    const auto successorPayload = test::read(successor.payload + '/' + successor.files.front().relative);
    const auto configuredPort = saveListener(winner, false);
    const auto configPath = winner.profile + "/biglybt.config";
    auto settings = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(settings && settings->replaceValue("Plugin.xmwebui.xmui.next.id", "i60e"));
    test::write(configPath, QByteArray::fromStdString(settings->serialize()));

    QTRY_VERIFY_WITH_TIMEOUT(winner.ready() && successor.ready(), 15000);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(winner.native(), winner.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !snapshots.empty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc("xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const auto port = static_cast<quint16>(listening.last().at(1).toUInt());
    QCOMPARE(int(port), configuredPort);
    const auto credentials = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + credentials + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port, request({})));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto get = [&](QJsonArray selection) {
      const auto json = QJsonDocument(QJsonObject{{"method", "torrent-get"},
          {"arguments", QJsonObject{{"ids", std::move(selection)}, {"fields", QJsonArray{"id", "hashString"}}}}})
          .toJson(QJsonDocument::Compact);
      const auto response = exchange(port, request(json, session));
      return QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto first = QString::fromStdString(winner.hash->hex());
    const auto second = QString::fromStdString(successor.hash->hex());
    QVERIFY(get({first}).value("result").toString().contains("duplicate RPC identities"));
    QCOMPARE(test::read(winner.stateFile), winnerBefore);
    QCOMPARE(test::read(selectedState), successorBefore);
    const auto selected = get({second});
    QCOMPARE(selected.value("result"), QJsonValue("success"));
    QCOMPARE(selected.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"id", 60}, {"hashString", second}}}));
    const auto both = get({37, 60});
    QCOMPARE(both.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"id", 37}, {"hashString", first}},
            QJsonObject{{"id", 60}, {"hashString", second}}}));
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 12000);
    QCOMPARE(test::read(winner.stateFile), winnerBefore);
    QCOMPARE(test::read(successor.payload + '/' + successor.files.front().relative), successorPayload);
    const auto lease = storage::ProfileLease::acquire(winner.native());
    QVERIFY(lease);
    const auto profile = storage::readRpcProfileSnapshot(*lease, "xmwebui");
    QVERIFY(profile && profile->identities.size() == 2);
    QCOMPARE(profile->identities[0].id, std::optional<std::int64_t>{37});
    QCOMPARE(profile->identities[1].id, std::optional<std::int64_t>{60});
    QCOMPARE(profile->nextId, std::optional<std::int64_t>{61});
    qInfo("PASS selected stopped duplicate RPC successor repair preserves the first original ID");
  }

  void allocateRpcIdentity_data() {
    QTest::addColumn<bool>("viewOnly");
    QTest::addColumn<bool>("archived");
    QTest::addColumn<int>("counter");
    QTest::addColumn<bool>("cached");
    QTest::addColumn<bool>("duplicateCache");
    QTest::addColumn<int>("archiveCollision");
    QTest::addColumn<bool>("archiveWinner");
    QTest::addColumn<bool>("multifile");
    QTest::newRow("stopped-older-counter") << false << false << 40 << false << false << 0 << false << false;
    QTest::newRow("stopped-reserved-counter") << false << false << 60 << false << false << 0 << false << false;
    QTest::newRow("stopped-view-mode") << true << false << 60 << false << false << 0 << false << false;
    QTest::newRow("archived-older-counter") << false << true << 29 << false << false << 0 << false << false;
    QTest::newRow("archived-hidden-in-view") << true << true << 60 << false << false << 0 << false << false;
    QTest::newRow("stopped-authoritative-cache") << false << false << 40 << true << false << 0 << false << false;
    QTest::newRow("stopped-cache-view-mode") << true << false << 60 << true << false << 0 << false << false;
    QTest::newRow("stopped-duplicate-cache") << false << false << 40 << true << true << 0 << false << false;
    QTest::newRow("archive-duplicates-active") << false << true << 29 << false << false << 37 << false << false;
    QTest::newRow("archive-duplicates-archive-selected-winner") << false << true << 60 << false << false << 25 << true << false;
    QTest::newRow("archive-duplicates-hidden-in-view") << true << true << 60 << false << false << 37 << false << false;
    QTest::newRow("multifile-current-location") << false << false << 40 << false << false << 0 << false << true;
  }

  void allocateRpcIdentity() {
    QFETCH(bool, viewOnly);
    QFETCH(bool, archived);
    QFETCH(int, counter);
    QFETCH(bool, cached);
    QFETCH(bool, duplicateCache);
    QFETCH(int, archiveCollision);
    QFETCH(bool, archiveWinner);
    QFETCH(bool, multifile);
    test::OwnedEngineFixture fixture(multifile);
    std::vector<QByteArray> payloadBefore;
    for (const auto& file : fixture.files) { payloadBefore.push_back(test::read(fixture.payload + '/' + file.relative)); }
    saveId(fixture, archived ? 37 : (cached ? 88 : 0));
    saveArchive(fixture, archived ? archiveCollision : 41);
    {
      const auto preparation = storage::ProfileLease::acquire(fixture.native());
      QVERIFY(preparation && fixture.hash);
      const auto stopped = storage::applyLibraryCommand(*preparation, *fixture.hash, core::DownloadAction::Stop, {});
      QVERIFY(stopped && stopped->after.startup == core::StartupState::Stopped);
    }
    const auto configuredPort = saveListener(fixture, viewOnly);
    const auto directory = viewOnly ? std::string("generated-xmwebui") : std::string("xmwebui");
    const auto configPath = fixture.profile + QStringLiteral("/biglybt.config");
    auto config = core::Document::parse(test::read(configPath).toStdString());
    QVERIFY(config && config->replaceValue("Plugin." + directory + ".xmui.next.id",
        "i" + std::to_string(counter) + "e"));
    test::write(configPath, QByteArray::fromStdString(config->serialize()));
    const auto cachePath = fixture.profile + QStringLiteral("/active/cache.dat");
    QByteArray originalCache;
    if (cached) {
      QVERIFY(fixture.hash);
      saveCachedIdentity(fixture, cachePath, duplicateCache);
      originalCache = test::read(cachePath);
      const auto preparation = storage::ProfileLease::acquire(fixture.native());
      QVERIFY(preparation);
      const auto snapshot = storage::readRpcProfileSnapshot(*preparation, directory);
      QVERIFY(snapshot && snapshot->issues.empty() && !snapshot->library.cacheWarning && snapshot->library.cacheIssues.empty());
      QCOMPARE(snapshot->identities.front().origin, storage::RpcIdOrigin::Cache);
      QCOMPARE(snapshot->identities.front().id, std::optional<std::int64_t>{0});
    }

    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 10000);
    const auto library = qvariant_cast<ui::Presentation>(rows.last().at(0));
    QVERIFY(library && library->items.size() == 1);
    const auto named = QStringLiteral("6161616161616161616161616161616161616161");
    const auto unnamed = QStringLiteral("6262626262626262626262626262626262626262");
    const auto hash = archived ? (archiveWinner ? named : unnamed) : library->items.front().hash;
    QVERIFY(bridge.startSavedLocalRpc(directory));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const auto port = static_cast<quint16>(listening.last().at(1).toUInt());
    QCOMPARE(int(port), configuredPort);
    const auto originalState = test::read(fixture.stateFile);
    const auto archive = test::read(fixture.profile + QStringLiteral("/dlarchive.config"));
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto idHeader = sessionId(exchange(port, request({})));
    QVERIFY(!idHeader.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + idHeader + "\r\n";
    const auto get = [&](QJsonArray select, QJsonArray fields = {"id", "hashString"}) {
      const auto json = QJsonDocument(QJsonObject{{"method", "torrent-get"},
          {"arguments", QJsonObject{{"ids", std::move(select)}, {"fields", std::move(fields)}}}})
          .toJson(QJsonDocument::Compact);
      const auto http = exchange(port, request(json, session));
      return QJsonDocument::fromJson(http.mid(http.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto beforeInvalid = test::read(configPath);
    const auto invalidQuery = QJsonDocument(QJsonObject{{"method", "torrent-get"}, {"arguments", QJsonObject{
        {"ids", QJsonArray{hash}}, {"fields", QJsonArray{"peers"}}, {"peer-fields", QJsonArray{false}}}}})
        .toJson(QJsonDocument::Compact);
    const auto rejected = exchange(port, request(invalidQuery, session));
    QVERIFY(rejected.contains("Peer fields must be a list of strings."));
    const auto invalidFiles = QJsonDocument(QJsonObject{{"method", "torrent-get"}, {"arguments", QJsonObject{
        {"ids", QJsonArray{hash}}, {"fields", QJsonArray{"files"}}, {"file-indexes-42", false}}}})
        .toJson(QJsonDocument::Compact);
    const auto rejectedFiles = exchange(port, request(invalidFiles, session));
    QVERIFY(rejectedFiles.contains("The file indices or file hashes are invalid"));
    const auto overLimit = QJsonDocument(QJsonObject{{"method", "torrent-get"}, {"arguments", QJsonObject{
        {"ids", QJsonArray{hash}}, {"fields", QJsonArray{"files"}},
        {"files-hc-42", QStringLiteral("x,").repeated(10000) + u'x'}}}}).toJson(QJsonDocument::Compact);
    const auto rejectedCsv = exchange(port, request(overLimit, session));
    QVERIFY(rejectedCsv.contains("The file indices or file hashes are invalid"));
    const auto twoLists = QJsonDocument(QJsonObject{{"method", "torrent-get"}, {"arguments", QJsonObject{
        {"ids", QJsonArray{hash}}, {"fields", QJsonArray{"files"}},
        {"files-hc-42", QStringLiteral("x,").repeated(5000)},
        {"files-hc-43", QStringLiteral("x,").repeated(5001)}}}}).toJson(QJsonDocument::Compact);
    const auto aggregateCsv = exchange(port, request(twoLists, session));
    QVERIFY(aggregateCsv.contains("The file indices or file hashes are invalid"));
    QCOMPARE(test::read(configPath), beforeInvalid);
    QCOMPARE(test::read(fixture.stateFile), originalState);
    QCOMPARE(test::read(fixture.profile + QStringLiteral("/dlarchive.config")), archive);
    if (cached) { QCOMPARE(test::read(cachePath), originalCache); }
    const auto allocated = get({hash});
    const auto issued = std::max(archived ? 38 : 42, counter);
    if (viewOnly && archived) {
      QCOMPARE(allocated.value("result"), QJsonValue("success"));
      QCOMPARE(allocated.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{}));
    } else if (viewOnly || duplicateCache) {
      QVERIFY(allocated.value("result") != QJsonValue("success"));
      QCOMPARE(test::read(fixture.stateFile), originalState);
    } else {
      QCOMPARE(allocated.value("result"), QJsonValue("success"));
      const auto returned = archiveWinner ? 25 : issued;
      const auto expected = QJsonArray{QJsonObject{{"id", returned}, {"hashString", hash}}};
      QCOMPARE(allocated.value("arguments").toObject().value("torrents"), QJsonValue(expected));
      QCOMPARE(get({hash}), allocated);
      QCOMPARE(get({returned}), allocated);
      if (cached || multifile) {
        const auto timestamps = get({returned}, {"addedDate"});
        QCOMPARE(timestamps.value("result"), QJsonValue("success"));
        QCOMPARE(timestamps.value("arguments").toObject().value("torrents"),
            QJsonValue(QJsonArray{QJsonObject{{"addedDate", cached ? 1700000654 : 1700000432}}}));
      }
      if (multifile) {
        const auto directory = get({returned}, {"downloadDir"});
        QCOMPARE(directory.value("result"), QJsonValue("success"));
        QCOMPARE(directory.value("arguments").toObject().value("torrents"),
            QJsonValue(QJsonArray{QJsonObject{{"downloadDir", fixture.payload + QStringLiteral("/bundle")}}}));
        qInfo("PASS original multifile data root and stored addition time over local RPC");
      }
      if (archiveCollision) {
        const auto repair = get({issued}).value("arguments").toObject().value("torrents");
        QCOMPARE(repair, QJsonValue(QJsonArray{QJsonObject{{"id", issued}, {"hashString", unnamed}}}));
        const auto active = get({37}).value("arguments").toObject().value("torrents");
        QCOMPARE(active, QJsonValue(QJsonArray{QJsonObject{{"id", 37}, {"hashString", library->items.front().hash}}}));
        qInfo("PASS archived RPC duplicate successor repair retains the first original identity");
      }
    }
    const auto archiveAfter = test::read(fixture.profile + QStringLiteral("/dlarchive.config"));
    if (archived && !viewOnly) {
      const auto before = core::Document::parse(archive.toStdString());
      const auto after = core::Document::parse(archiveAfter.toStdString());
      QVERIFY(before && after && before->find("stubs") && after->find("stubs"));
      const auto& original = before->find("stubs")->children.front();
      const auto& preserved = after->find("stubs")->children.front();
      QCOMPARE(archive.mid(original.begin, original.end - original.begin),
          archiveAfter.mid(preserved.begin, preserved.end - preserved.begin));
      QCOMPARE(test::read(fixture.stateFile), originalState);
    } else {
      QCOMPARE(archiveAfter, archive);
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
    const auto reopened = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(reopened);
    const auto snapshot = storage::readRpcProfileSnapshot(*reopened, directory);
    QVERIFY(snapshot && snapshot->identities.size() == 3 && snapshot->nextId && snapshot->identities.front().id);
    QCOMPARE(*snapshot->nextId, qint64(viewOnly || duplicateCache ? counter : issued + 1));
    const qint64 expectedActive = archived ? 37 : (viewOnly || duplicateCache ? 0 : issued);
    const qint64 expectedArchive = archived ? (viewOnly ? archiveCollision : issued) : 41;
    QCOMPARE(*snapshot->identities.front().id, expectedActive);
    QVERIFY(snapshot->identities.back().id);
    QCOMPARE(*snapshot->identities.back().id, expectedArchive);
    if (cached && (viewOnly || duplicateCache)) {
      QCOMPARE(snapshot->identities.front().origin, storage::RpcIdOrigin::Cache);
      QCOMPARE(test::read(cachePath), originalCache);
      if (duplicateCache) { qInfo("PASS duplicate original cache identity refuses mutation before allocating its counter"); }
    } else if (cached) {
      QCOMPARE(snapshot->identities.front().origin, storage::RpcIdOrigin::Primary);
      const auto primary = core::Document::parse(test::read(fixture.stateFile).toStdString());
      QVERIFY(primary && primary->find("attributes") && primary->find("opaque.fixture"));
      const auto* opaque = primary->find("attributes")->find("opaque.cache");
      QVERIFY(opaque && opaque->bytes == "retain-this");
      const auto prior = storage::EncodedDocument::parse(originalCache.toStdString());
      const auto current = storage::EncodedDocument::parse(test::read(cachePath).toStdString());
      QVERIFY(prior && prior->compressed() && current && current->compressed());
      const auto& preimage = prior->document();
      const auto& postimage = current->document();
      const auto* oldRows = preimage.find("state");
      const auto* newRows = postimage.find("state");
      QVERIFY(oldRows && oldRows->children.size() == 2 && newRows && newRows->children.size() == 1);
      const auto& oldNeighbor = oldRows->children.back();
      const auto& newNeighbor = newRows->children.front();
      QCOMPARE(preimage.originalBytes().substr(oldNeighbor.begin, oldNeighbor.end - oldNeighbor.begin),
          postimage.originalBytes().substr(newNeighbor.begin, newNeighbor.end - newNeighbor.begin));
      QVERIFY(postimage.find("opaque") && postimage.find("opaque")->bytes == "preserve");
      qInfo("PASS authoritative original cache identity hydrates primary and preserves neighboring cache bytes");
    }
    for (std::size_t index = 0; index < fixture.files.size(); ++index) {
      const auto& file = fixture.files[index];
      const auto path = fixture.payload + '/' + file.relative;
      struct stat current{};
      QVERIFY(::stat(path.toStdString().c_str(), &current) == 0);
      QCOMPARE(current.st_dev, file.before.st_dev);
      QCOMPARE(current.st_ino, file.before.st_ino);
      QCOMPARE(test::read(path), payloadBefore[index]);
    }
  }

  void refuseAmbiguousArchiveRepair() {
    test::OwnedEngineFixture fixture(false);
    saveId(fixture, 37);
    saveArchive(fixture, 37);
    const auto path = fixture.profile + QStringLiteral("/dlarchive.config");
    const auto original = test::read(path).toStdString();
    auto archive = core::Document::parse(original);
    QVERIFY(archive);
    const auto* stubs = archive->find("stubs");
    QVERIFY(stubs && stubs->children.size() == 2);
    const auto bytes = [&](std::size_t index) {
      const auto& row = stubs->children.at(index);
      return original.substr(row.begin, row.end - row.begin);
    };
    auto selected = core::Document::parse(bytes(0));
    auto duplicate = core::Document::parse(bytes(1));
    QVERIFY(selected && duplicate &&
        selected->replaceValue("attr", "d25:Plugin.xmwebui.xmui.dl.idi0ee") &&
        duplicate->replaceValue("attr", "d25:Plugin.xmwebui.xmui.dl.idi90ee"));
    QVERIFY(archive->replaceValue("stubs", "l" + selected->serialize() + bytes(1) + duplicate->serialize() + "e"));
    const auto ambiguous = QByteArray::fromStdString(archive->serialize());
    test::write(path, ambiguous);
    const auto config = fixture.profile + QStringLiteral("/biglybt.config");
    auto settings = core::Document::parse("de");
    QVERIFY(settings && settings->replaceValue("Plugin.xmwebui.xmui.next.id", "i41e"));
    test::write(config, QByteArray::fromStdString(settings->serialize()));
    const auto originalConfig = test::read(config);
    const auto lease = storage::ProfileLease::acquire(fixture.native());
    const auto hash = core::TorrentHash::parse(std::string(20, 'a'));
    QVERIFY(lease && hash);
    const auto repaired = storage::allocateRpcIdentity(*lease, "xmwebui", *hash, storage::RpcIdentityMember::Archived);
    QVERIFY(!repaired && repaired.error().code == storage::ErrorCode::Conflict &&
        repaired.error().message == "A duplicate RPC identity has an ambiguous torrent hash");
    QCOMPARE(test::read(path), ambiguous);
    QCOMPARE(test::read(config), originalConfig);
  }

  void setTorrentRates_data() {
    QTest::addColumn<bool>("viewOnly");
    QTest::newRow("full-with-stopped-and-retained-controls") << false;
    QTest::newRow("view-denied") << true;
  }

  void setTorrentRates() {
    QFETCH(bool, viewOnly);
    test::OwnedEngineFixture fixture(false);
    for (const auto& file : fixture.files) { test::write(fixture.payload + '/' + file.relative, file.expected); }
    saveId(fixture, 37);
    {
      const auto setup = storage::ProfileLease::acquire(fixture.native());
      QVERIFY(setup && fixture.hash);
      const auto stopped = storage::applyLibraryCommand(*setup, *fixture.hash, core::DownloadAction::Stop, {});
      QVERIFY(stopped && stopped->after.startup == core::StartupState::Stopped);
    }
    const auto configPath = fixture.profile + "/downloads.config";
    const auto before = test::read(configPath);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    const auto configuredPort = saveListener(fixture, viewOnly);
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.empty(), 10000);
    QVERIFY(bridge.startSavedLocalRpc(viewOnly ? "generated-xmwebui" : "xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 10000);
    QVERIFY2(listening.size() == 1, messages.isEmpty() ? "" : qPrintable(messages.last().first().toString()));
    const auto port = static_cast<quint16>(listening.last().at(1).toUInt());
    QCOMPARE(int(port), configuredPort);
    const auto credentials = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& session = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + credentials + session + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port, request({})));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto rpc = [&](const QByteArray& json) {
      const auto answer = exchange(port, request(json, session));
      return QJsonDocument::fromJson(answer.mid(answer.indexOf("\r\n\r\n") + 4)).object();
    };
    const QByteArray set = R"({"method":"torrent-set","arguments":{"ids":[37],"downloadLimit":12345,"downloadLimited":true,"uploadLimit":8192}})";
    const auto rawLimits = [&] {
      auto doc = core::Document::parse(test::read(configPath).toStdString());
      const auto* list = doc ? doc->find("downloads") : nullptr;
      if (!list || list->children.size() != 1) { return std::array<std::int64_t, 2>{-2, -2}; }
      const auto& row = list->children.front();
      const auto limit = [&](std::string_view key) {
        const auto* value = row.find(key);
        return value && value->type == core::Node::Type::Integer ? value->integer : std::int64_t{0};
      };
      return std::array{limit("maxdl"), limit("maxul")};
    };
    if (viewOnly) {
      QCOMPARE(exchange(port, request(set, session)).left(12), QByteArray("HTTP/1.1 403"));
      QCOMPARE(test::read(configPath), before);
    } else {
      auto unsafe = request(set, session);
      unsafe.replace(credentials, "");
      QCOMPARE(exchange(port, unsafe).left(12), QByteArray("HTTP/1.1 401"));
      const auto unsupported = rpc(R"({"method":"torrent-set","arguments":{"ids":[37],"downloadLimit":2147483648,"downloadLimited":true}})");
      QVERIFY(unsupported.value("result").toString().contains("supported integer"));
      QCOMPARE(test::read(configPath), before);
      QCOMPARE(rpc(set).value("result"), QJsonValue("success"));
      QCOMPARE(rawLimits(), (std::array<std::int64_t, 2>{12345, 0}));
      const auto cleared = rpc(R"({"jsonrpc":"2.0","method":"torrent_set","id":83,"params":{"ids":[37],"download_limited":false,"upload_limit":8192,"upload_limited":true}})");
      QCOMPARE(cleared.value("id"), QJsonValue(83));
      QCOMPARE(cleared.value("result"), QJsonValue(QJsonObject{}));
      QCOMPARE(rawLimits(), (std::array<std::int64_t, 2>{0, 8192}));
      const auto values = rpc(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["downloadLimit","downloadLimited","uploadLimit","uploadLimited"]}})");
      const QJsonObject expected{{"downloadLimit", 0}, {"downloadLimited", false}, {"uploadLimit", 8}, {"uploadLimited", true}};
      QCOMPARE(values.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{expected}));
      QCOMPARE(rpc(R"({"method":"torrent-start-now","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
      QTRY_VERIFY_WITH_TIMEOUT(qvariant_cast<ui::Presentation>(rows.last().at(0))->items.front().providerAdmission, 10000);
      const auto retained = rpc(set);
      QVERIFY(retained.value("result").toString().contains("Stop the torrent") ||
          retained.value("result").toString().contains("stop and retire"));
      QCOMPARE(rawLimits(), (std::array<std::int64_t, 2>{0, 8192}));
      qInfo("PASS original stopped torrent rate writes in bytes per second over both RPC dialects");
    }
    QVERIFY(bridge.closeSession());
    QTRY_VERIFY_WITH_TIMEOUT(closed.size() == 1, 15000);
    if (!viewOnly) { QCOMPARE(rawLimits(), (std::array<std::int64_t, 2>{0, 8192})); }
    for (const auto& file : fixture.files) { QCOMPARE(test::read(fixture.payload + '/' + file.relative), file.expected); }
  }

  void reportCommittedRemoval_data() {
    QTest::addColumn<int>("mode");
    QTest::newRow("desktop-approval") << 0;
    QTest::newRow("transmission-full") << 1;
    QTest::newRow("jsonrpc2-full-retained") << 2;
    QTest::newRow("transmission-view") << 3;
  }

  void reportCommittedRemoval() {
    QFETCH(int, mode);
    const bool retained = mode == 2;
    const bool view = mode == 3;
    test::OwnedEngineFixture fixture(false);
    if (retained) {
      for (const auto& file : fixture.files) { test::write(fixture.payload + '/' + file.relative, file.expected); }
    }
    std::vector<QByteArray> payloadBefore;
    for (const auto& file : fixture.files) { payloadBefore.push_back(test::read(fixture.payload + '/' + file.relative)); }
    saveId(fixture, 37);
    saveArchive(fixture);
    const auto archivePath = fixture.profile + QStringLiteral("/dlarchive.config");
    const auto archiveBytes = test::read(archivePath);
    const auto configuredPort = saveListener(fixture, view);
    {
      const auto preparation = storage::ProfileLease::acquire(fixture.native());
      QVERIFY(preparation && fixture.hash);
      const auto stopped = storage::applyLibraryCommand(*preparation, *fixture.hash, core::DownloadAction::Stop, {});
      QVERIFY(stopped && stopped->after.startup == core::StartupState::Stopped);
    }

    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    app::SessionBridge bridge;
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy sessions(&bridge, &app::SessionBridge::columnLayoutSessionReady);
    QSignalSpy listening(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy plans(&bridge, &app::SessionBridge::fileOperationPrepared);
    QSignalSpy operations(&bridge, &app::SessionBridge::fileOperationFinished);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty() && sessions.size() == 1, 10000);
    QVERIFY(bridge.startSavedLocalRpc(view ? "generated-xmwebui" : "xmwebui"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && listening.size() == 1, 10000);
    const auto port = static_cast<quint16>(listening.last().at(1).toUInt());
    QCOMPARE(int(port), configuredPort);

    const auto auth = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& headers = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + auth + headers + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto token = sessionId(exchange(port, request({})));
    QVERIFY(!token.isEmpty());
    const auto session = "X-Transmission-Session-Id: " + token + "\r\n";
    const auto rpc = [&](const QByteArray& body) {
      const auto answer = exchange(port, request(body, session));
      return QJsonDocument::fromJson(answer.mid(answer.indexOf("\r\n\r\n") + 4)).object();
    };
    const QByteArray recent = R"({"method":"torrent-get","arguments":{"ids":"recently-active","fields":["id"]}})";
    const auto original = rpc(recent).value("arguments").toObject();
    QJsonArray originalRows{QJsonObject{{"id", 37}}};
    if (!view) {
      originalRows.push_back(QJsonObject{{"id", 25}});
      originalRows.push_back(QJsonObject{{"id", 41}});
    }
    QCOMPARE(original.value("torrents"), QJsonValue(originalRows));
    QVERIFY(!original.contains("removed"));

    const QByteArray removal = R"({"method":"torrent-remove","arguments":{"ids":[37],"delete-local-data":false}})";
    if (view) {
      QCOMPARE(exchange(port, request(removal, session)).left(12), QByteArray("HTTP/1.1 403"));
      QVERIFY(!rpc(recent).value("arguments").toObject().contains("removed"));
      QVERIFY(QFileInfo::exists(fixture.stateFile));
      QCOMPARE(test::read(archivePath), archiveBytes);
      for (std::size_t index = 0; index < fixture.files.size(); ++index) {
        QCOMPARE(test::read(fixture.payload + '/' + fixture.files[index].relative), payloadBefore[index]);
      }
      QVERIFY(bridge.closeSession());
      QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
      return;
    }
    if (mode == 0) {
      const auto review = [&](quint64 id) {
        const auto library = qvariant_cast<ui::Presentation>(rows.last().at(0));
        const ui::Target target{library->items.front().hash, library->revision};
        return ui::FileOperationRequest{sessions[0][0].toULongLong(), id, library->revision, target,
            ui::FileOperation::RemoveKeepData, {}, false};
      };
      QVERIFY(bridge.prepareFileOperation(review(1)));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && plans.size() == 1, 10000);
      const auto first = qvariant_cast<ui::FileOperationPlanPresentation>(plans.last().at(0));
      QVERIFY2(first && first->failure.isEmpty(), first ? qPrintable(first->failure) : "missing first plan");
      auto rejected = std::make_shared<ui::FileOperationPlanPacket>(*first);
      rejected->approvalScopeDigest += 'x';
      QVERIFY(bridge.executeFileOperation({rejected, false, false}));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && operations.size() == 1, 10000);
      QVERIFY(!qvariant_cast<ui::FileOperationResultPresentation>(operations.last().at(0))->completed);
      QVERIFY(!rpc(recent).value("arguments").toObject().contains("removed"));

      QVERIFY(bridge.prepareFileOperation(review(2)));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && plans.size() == 2, 10000);
      const auto approved = qvariant_cast<ui::FileOperationPlanPresentation>(plans.last().at(0));
      QVERIFY2(approved && approved->failure.isEmpty(), approved ? qPrintable(approved->failure) : "missing final plan");
      QVERIFY(bridge.executeFileOperation({approved, false, false}));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && operations.size() == 2, 15000);
      const auto finished = qvariant_cast<ui::FileOperationResultPresentation>(operations.last().at(0));
      QVERIFY2(finished && finished->completed, finished ? qPrintable(finished->failure) : "missing result");
    } else {
      auto unauthenticated = request(removal, session);
      unauthenticated.replace(auth, "");
      QCOMPARE(exchange(port, unauthenticated).left(12), QByteArray("HTTP/1.1 401"));
      const auto deleteData = rpc(R"({"method":"torrent-remove","arguments":{"ids":[37],"delete-local-data":true}})");
      QVERIFY(deleteData.value("result").toString().contains("keeping the local data"));
      const auto archived = rpc(R"({"method":"torrent-remove","arguments":{"ids":[25]}})");
      QVERIFY(archived.value("result").toString().contains("Restore"));
      QVERIFY(!rpc(recent).value("arguments").toObject().contains("removed"));
      if (retained) {
        QCOMPARE(rpc(R"({"method":"torrent-start-now","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
        QTRY_VERIFY_WITH_TIMEOUT(qvariant_cast<ui::Presentation>(rows.last().at(0))->items.front().providerAdmission, 10000);
        const auto removed = rpc(R"({"jsonrpc":"2.0","id":87,"method":"torrent_remove","params":{"ids":[37],"delete_local_data":false}})");
        QCOMPARE(removed.value("id"), QJsonValue(87));
        QCOMPARE(removed.value("result"), QJsonValue(QJsonObject{}));
      } else {
        const auto key = QString::fromStdString(fixture.hash->hex());
        const auto heldPath = fixture.profile + "/BiglyBTC.rpc-intake." + key + ".config";
        test::write(heldPath, "d4:hash40:" + key.toLatin1() + "e");
        QCOMPARE(rpc(R"({"method":"torrent-remove","arguments":{"ids":[37]}})").value("result"), QJsonValue("success"));
        QVERIFY(!QFileInfo::exists(heldPath));
      }
      qInfo("PASS authenticated RPC Keep Data removes the original record and queues one committed receipt");
    }
    const auto regular = rpc(R"({"method":"torrent-get","arguments":{"fields":["id"]}})").value("arguments").toObject();
    QCOMPARE(regular.value("torrents"), QJsonValue(QJsonArray{QJsonObject{{"id", 25}}, QJsonObject{{"id", 41}}}));
    QVERIFY(!regular.contains("removed"));
    const auto delta = rpc(R"({"jsonrpc":"2.0","id":52,"method":"torrent_get","params":{"ids":"recently_active","fields":["id"]}})").value("result").toObject();
    QCOMPARE(delta.value("torrents"), QJsonValue(QJsonArray{}));
    QCOMPARE(delta.value("removed"), QJsonValue(QJsonArray{37}));
    QVERIFY(!rpc(recent).value("arguments").toObject().contains("removed"));

    const auto saved = core::Document::parse(test::read(fixture.profile + QStringLiteral("/downloads.config")).toStdString());
    QVERIFY(saved);
    const auto library = core::readLibrary(*saved);
    QVERIFY(library && library->downloads.empty());
    QVERIFY(!QFileInfo::exists(fixture.stateFile));
    QCOMPARE(test::read(archivePath), archiveBytes);
    for (std::size_t index = 0; index < fixture.files.size(); ++index) {
      QCOMPARE(test::read(fixture.payload + '/' + fixture.files[index].relative), payloadBefore[index]);
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
    qInfo("PASS committed Keep Data removal reported once and rejected approval emits nothing");
  }

  void actualProfileDispatch_data() {
    QTest::addColumn<bool>("saved");
    QTest::addColumn<bool>("viewOnly");
    QTest::newRow("explicit-credentials") << false << false;
    QTest::newRow("original-profile-menu") << true << false;
    QTest::newRow("original-view-mode") << true << true;
  }

  void actualProfileDispatch() {
    QFETCH(bool, saved);
    QFETCH(bool, viewOnly);
    test::OwnedEngineFixture fixture(false);
    saveId(fixture, 37);
    saveArchive(fixture);
    QVERIFY(fixture.hash);
    QCOMPARE(QString::fromStdString(fixture.hash->hex()), QStringLiteral("84821F338303FE225D8A8B53D8B69A44EEAE89EB"));
    libtorrent::entry tagConfig;
    auto& tag = tagConfig["3"]["41"];
    tag["n"] = "Owned \xce\xb2";
    tag["o"] = libtorrent::entry::list_type{libtorrent::entry("QSBB6M4DAP7CEXMKRNJ5RNU2ITXK5CPL")};
    auto& tagOptions = tag["c"];
    tagOptions["col.rgb"] = "12,34,56";
    tagOptions["gr"] = "Owned";
    tagOptions["vis"] = 0;
    const auto originalLocations = std::array{
        std::pair{"fl.init", "initial-save-folder"}, std::pair{"fl.comp", "move-on-complete"},
        std::pair{"fl.copy", "copy-on-complete"}, std::pair{"fl.rem", "move-on-remove"}};
    QJsonObject locations;
    for (const auto& [key, field] : originalLocations) {
      const auto path = QDir::toNativeSeparators(fixture.profile + '/' + QLatin1StringView(field));
      tagOptions[key] = path.toStdString();
      locations.insert(QLatin1StringView(field), path);
      locations.insert(QString::fromLatin1(field) + "-flags", 1);
    }
    tagOptions["fl.comp.o"] = 2;
    tagOptions["fl.rem.o"] = 0;
    tagOptions["max.t"] = 4294967376LL;
    tagOptions["max.t.r"] = 4;
    tagOptions["max.t.o"] = 1;
    locations.insert("move-on-complete-flags", 2);
    locations.insert("move-on-remove-flags", 0);
    const auto tagPath = fixture.profile + QStringLiteral("/tag.config");
    const auto tagBytes = QByteArray::fromStdString(test::encoded(tagConfig));
    test::write(tagPath, tagBytes);
    libtorrent::entry followed, discovered, subscriptions;
    followed["name"] = "Original feed";
    followed["local_name"] = "Owned feed";
    followed["public_key"] = "p10-owned-key";
    followed["version"] = 4;
    followed["subscribed"] = 1;
    followed["history"]["enabled"] = 0;
    followed["history"]["num_unread"] = 3;
    followed["hupv"] = 5;
    followed["tag"] = 12884901929LL;
    discovered["name"] = "Discovered feed";
    discovered["public_key"] = "p10-following-key";
    discovered["version"] = 1;
    subscriptions["subs"] = libtorrent::entry::list_type{followed, discovered};
    test::write(fixture.profile + QStringLiteral("/subscriptions.config"), QByteArray::fromStdString(test::encoded(subscriptions)));
    QVERIFY(QDir().mkpath(fixture.profile + QStringLiteral("/subs")));
    libtorrent::entry resultRow, deletedRow, history;
    resultRow["key"] = "owned-res1";
    resultRow["read"] = 0;
    resultRow["result_json"] = R"({"n":"Owned result","l":"123.456 MB","ts":"9000000000000","subs_id":"overwritten"})";
    deletedRow["key"] = "del-result";
    deletedRow["read"] = 1;
    deletedRow["deleted"] = 1;
    history["results"] = libtorrent::entry::list_type{resultRow, deletedRow};
    const auto historyPath = fixture.profile + QStringLiteral("/subs/F88D191296815362AF54.results");
    const auto historyBytes = QByteArray::fromStdString(test::encoded(history));
    test::write(historyPath, historyBytes);
    saveTorrentTransferPrefix(fixture, viewOnly);
    const auto stateBytes = test::read(fixture.stateFile).toStdString();
    auto state = core::Document::parse(stateBytes);
    QVERIFY(state && state->find("attributes"));
    const auto attrsBytes = core::encodeValue(*state->find("attributes"));
    QVERIFY(attrsBytes);
    auto attrs = core::Document::parse(*attrsBytes);
    const auto sid = QByteArray::fromHex("F88D191296815362AF54").toStdString();
    libtorrent::entry linked;
    linked["s"] = libtorrent::entry::list_type{libtorrent::entry(sid), libtorrent::entry(sid), libtorrent::entry("invalid short ID")};
    QVERIFY(attrs && attrs->replaceValue("Plugin.<internal>.azsubs.subs_info", test::encoded(linked)) &&
        state->replaceValue("attributes", attrs->serialize()));
    test::write(fixture.stateFile, QByteArray::fromStdString(state->serialize()));
    if (saved && !viewOnly) {
      const auto preparation = storage::ProfileLease::acquire(fixture.native());
      QVERIFY(preparation && fixture.hash);
      const auto stopped = storage::applyLibraryCommand(*preparation, *fixture.hash, core::DownloadAction::Stop, {});
      QVERIFY(stopped && stopped->after.startup == core::StartupState::Stopped);
    }
    const auto configuredPort = saved ? saveListener(fixture, viewOnly) : 0;
    if (!saved) {
      auto settings = core::Document::parse("de");
      QVERIFY(settings);
      addRemoteProfileFields(fixture, *settings, false);
      test::write(fixture.profile + QStringLiteral("/biglybt.config"), QByteArray::fromStdString(settings->serialize()));
    }
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 15000);
    app::SessionBridge bridge;
    ui::LibraryWindow window;
    app::bindLocalRpcControls(window, bridge);
    connect(&bridge, &app::SessionBridge::columnLayoutSessionReady, &window, &ui::LibraryWindow::beginColumnLayoutSession);
    connect(&bridge, &app::SessionBridge::busyChanged, &window, &ui::LibraryWindow::setBusy);
    QSignalSpy rows(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy endpoints(&bridge, &app::SessionBridge::localRpcReady);
    QSignalSpy overall(&bridge, &app::SessionBridge::overallReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !rows.isEmpty(), 10000);
    const auto library = qvariant_cast<ui::Presentation>(rows.last().at(0));
    QVERIFY(library && library->items.size() == 1);
    QVERIFY(!bridge.startLocalRpc(0, "", "generated-token"));
    if (viewOnly) {
      QVERIFY(bridge.startSavedLocalRpc("generated-xmwebui"));
    } else if (saved) {
      auto* action = window.findChild<QAction*>("classic-local-rpc");
      QVERIFY(action);
      action->trigger();
    } else {
      QVERIFY(bridge.startLocalRpc(0, "generated-user", "generated-token"));
    }
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && endpoints.size() == 1, 10000);
    const auto port = static_cast<quint16>(endpoints.last().at(1).toUInt());
    QVERIFY(port);
    if (saved) { QCOMPARE(int(port), configuredPort); }
    const auto basic = "Authorization: Basic " + QByteArray("generated-user:generated-token").toBase64() + "\r\n";
    const auto request = [&](const QByteArray& json, const QByteArray& headers = {}) {
      return "POST /transmission/rpc HTTP/1.1\r\nHost: 127.0.0.1:" + QByteArray::number(port) +
          "\r\n" + basic + headers + "Content-Length: " + QByteArray::number(json.size()) + "\r\n\r\n" + json;
    };
    const auto challenge = exchange(port, request({}));
    QVERIFY(challenge.startsWith("HTTP/1.1 409 "));
    const auto session = sessionId(challenge);
    QVERIFY(!session.isEmpty());
    const auto hasSession = "X-Transmission-Session-Id: " + session + "\r\n";
    const auto answer = exchange(port, request(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["id","name","hashString","totalSize"]},"tag":4})", hasSession));
    QVERIFY(answer.startsWith("HTTP/1.1 200 "));
    const auto result = QJsonDocument::fromJson(answer.mid(answer.indexOf("\r\n\r\n") + 4)).object();
    QCOMPARE(result.value("result").toString(), QStringLiteral("success"));
    QCOMPARE(result.value("tag").toInt(), 4);
    const auto returned = result.value("arguments").toObject().value("torrents").toArray();
    QCOMPARE(returned.size(), 1);
    const auto torrent = returned.first().toObject();
    QCOMPARE(torrent.value("id").toInteger(), qint64{37});
    QCOMPARE(torrent.value("name").toString(), library->items.front().name);
    QCOMPARE(torrent.value("hashString").toString(), QString::fromStdString(fixture.hash->hex()));
    QCOMPARE(torrent.value("totalSize").toInteger(), qint64{test::OwnedEngineFixture::PayloadBytes});
    const auto rpcResult = [&](const QByteArray& json) {
      const auto wire = exchange(port, request(json, hasSession));
      test::require(wire.startsWith("HTTP/1.1 200 "), "Read authenticated RPC data");
      return QJsonDocument::fromJson(wire.mid(wire.indexOf("\r\n\r\n") + 4)).object();
    };
    const auto tags = rpcResult(R"({"method":"tags-get-list","arguments":{"fields":["uid","name"]}})");
    constexpr qint64 manualUid = (qint64{3} << 32) | 41;
    const QJsonObject manualTag{{"name", QStringLiteral("Owned β")}, {"uid", manualUid}};
    const QJsonObject tagList{{"tags-hc", "9fde86de86"}, {"tags", QJsonArray{manualTag}}};
    QCOMPARE(tags.value("arguments"), QJsonValue(tagList));
    QCOMPARE(rpcResult(R"({"jsonrpc":"2.0","id":63,"method":"tags_get_list","params":{"fields":["name","uid"]}})")
        .value("result"), QJsonValue(tagList));
    const QJsonObject hashOnly{{"tags-hc", "9fde86de86"}};
    QCOMPARE(rpcResult(R"({"jsonrpc":"2.0","id":64,"method":"tags_get_list","params":{"fields":["name","uid"],"tags-hc":"9fde86de86"}})")
        .value("result"), QJsonValue(hashOnly));
    const auto selectedTag = rpcResult(R"({"method":"tags-get-list","arguments":{"fields":["count","id","type","visible","color","group"]}})");
    const QJsonObject selectedFields{{"count", 1}, {"id", 41}, {"type", 3}, {"visible", false}, {"color", "#0c2238"}, {"group", "Owned"}};
    QCOMPARE(selectedTag.value("arguments").toObject().value("tags"), QJsonValue(QJsonArray{selectedFields}));
    const auto properties = rpcResult(R"({"method":"tags-get-list","arguments":{"fields":["file-location","limit"]}})")
        .value("arguments").toObject();
    const QJsonObject tagLimits{{"max-taggables", 80}, {"removal-strategy", 4}, {"ordering", 1}};
    QCOMPARE(properties.value("tags-hc"), QJsonValue("fffffffc7ef8cf95"));
    QCOMPARE(properties.value("tags"), QJsonValue(QJsonArray{QJsonObject{{"file-location", locations}, {"limit", tagLimits}}}));
    QCOMPARE(rpcResult(R"({"jsonrpc":"2.0","id":65,"method":"tags_get_list","params":{"fields":["limit","file-location"]}})")
        .value("result"), QJsonValue(properties));
    QCOMPARE(test::read(tagPath), tagBytes);
    for (const auto& [key, field] : originalLocations) {
      QVERIFY(!QFileInfo::exists(locations.value(QLatin1StringView(field)).toString()));
    }
    QCOMPARE(rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["tag-uids"]}})")
        .value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{QJsonObject{{"tag-uids", QJsonArray{manualUid}}}}));
    const QJsonArray modernTagUids{QJsonObject{{"tag_uids", QJsonArray{manualUid}}}};
    for (const auto field : {"tag-uids", "tag_uids"}) {
      const QJsonObject parameters{{"ids", QJsonArray{37}}, {"fields", QJsonArray{field}}};
      const QJsonObject call{{"jsonrpc", "2.0"}, {"id", 65}, {"method", "torrent_get"}, {"params", parameters}};
      QCOMPARE(rpcResult(QJsonDocument(call).toJson(QJsonDocument::Compact))
          .value("result").toObject().value("torrents"), QJsonValue(modernTagUids));
    }
    const auto readSubscriptions = rpcResult(R"({"method":"subscription-get","arguments":{"fields":["name","subscribed","newResultsCount","highestVersion","tagUID"]}})");
    const QJsonObject ownedSubscription{{"name", "Owned feed"}, {"subscribed", true},
        {"newResultsCount", 3}, {"highestVersion", 5}, {"tagUID", manualUid}};
    QCOMPARE(readSubscriptions.value("arguments").toObject().value("subscriptions"),
        QJsonValue(QJsonObject{{"7CGRSEUWQFJWFL2U", ownedSubscription}}));
    const auto explicitSubscriptions = rpcResult(R"({"jsonrpc":"2.0","id":66,"method":"subscription_get","params":{"ids":["YKSNYJSHWMCLJ3Y4","missing"],"fields":["name","subscribed"]}})");
    const QJsonObject discoveredSubscription{{"name", "Discovered feed"}, {"subscribed", false}};
    QCOMPARE(explicitSubscriptions.value("result").toObject().value("subscriptions"),
        QJsonValue(QJsonObject({{"YKSNYJSHWMCLJ3Y4", discoveredSubscription}, {"missing", QJsonObject{}}})));
    const auto allSubscriptions = rpcResult(R"({"jsonrpc":"2.0","id":67,"method":"subscription_get","params":{"subscribed-only":false,"fields":["name"]}})");
    QCOMPARE(allSubscriptions.value("result").toObject().value("subscriptions").toObject().size(), 2);
    const auto queriedHistory = rpcResult(R"({"method":"subscription-get","arguments":{"ids":"7CGRSEUWQFJWFL2U","fields":["results","resultsCount"],"results-fields":["subs_id","subs_is_read","n","l","d"]}})");
    const QJsonObject historyResult{{"subs_id", "N53W4ZLEFVZGK4ZR"}, {"subs_is_read", false},
        {"n", "Owned result"}, {"l", "123 MB"}, {"d", "< 1 h"}};
    const QJsonObject expectedHistory{{"results", QJsonArray{historyResult}}, {"resultsCount", 1}};
    QCOMPARE(queriedHistory.value("arguments").toObject().value("subscriptions").toObject().value("7CGRSEUWQFJWFL2U"),
        QJsonValue(expectedHistory));
    const auto modernHistory = rpcResult(R"({"jsonrpc":"2.0","id":69,"method":"subscription_get","params":{"ids":"7CGRSEUWQFJWFL2U","fields":["results","resultsCount"],"results-fields":["subs_id","subs_is_read","n","l","d"]}})");
    QCOMPARE(modernHistory.value("result").toObject().value("subscriptions").toObject().value("7CGRSEUWQFJWFL2U"),
        QJsonValue(expectedHistory));
    QCOMPARE(test::read(historyPath), historyBytes);
    const auto byTorrentId = rpcResult(R"({"method":"subscription-get","arguments":{"torrent-ids":[37,999],"fields":["name"]}})");
    const QJsonObject expectedLinks{{"7CGRSEUWQFJWFL2U", QJsonObject{{"name", "Owned feed"}, {"torrentID", 37}}}};
    QCOMPARE(byTorrentId.value("arguments").toObject().value("subscriptions"), QJsonValue(expectedLinks));
    const QJsonObject linkParams{{"torrent-ids", QJsonArray{QString::fromStdString(fixture.hash->hex()).toLower()}},
        {"fields", QJsonArray{"name"}}};
    const QJsonObject linkCall{{"jsonrpc", "2.0"}, {"id", 71}, {"method", "subscription_get"}, {"params", linkParams}};
    QCOMPARE(rpcResult(QJsonDocument(linkCall).toJson(QJsonDocument::Compact)).value("result").toObject().value("subscriptions"),
        QJsonValue(expectedLinks));
    const auto ratio = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["uploadRatio"]}})");
    QCOMPARE(ratio.value("arguments").toObject().value("torrents"),
        QJsonValue(QJsonArray{QJsonObject{{"uploadRatio", 2.037}}}));
    const auto archivedRatio = rpcResult(R"({"jsonrpc":"2.0","id":59,"method":"torrent_get","params":{"ids":[25],"format":"table","fields":["upload_ratio"]}})");
    const auto ratioRows = archivedRatio.value("result").toObject().value("torrents").toArray();
    if (viewOnly) { QVERIFY(ratioRows.isEmpty()); }
    else { QCOMPARE(ratioRows, (QJsonArray{QJsonArray{"upload_ratio"}, QJsonArray{0}})); }
    const auto wideTorrent = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["id","name","hashString","totalSize","comment","creator","dateCreated","file-count","isPrivate","pieceCount","pieceSize","addedDate","downloadDir","downloadedEver","uploadedEver","rateDownload","rateUpload","downloadLimit","downloadLimited","uploadLimit","uploadLimited","haveUnchecked","isFinished","uploadRatio","seedRatioLimit","seedRatioMode","recheckProgress","metadataPercentComplete"]}})");
    QCOMPARE(wideTorrent.value("result"), QJsonValue(QStringLiteral("success")));
    const auto wideRow = wideTorrent.value("arguments").toObject().value("torrents").toArray().first().toObject();
    QCOMPARE(wideRow.size(), 28);
    QCOMPARE(wideRow.value("seedRatioLimit"), QJsonValue(0.0));
    QCOMPARE(wideRow.value("seedRatioMode"), QJsonValue(0));
    QCOMPARE(wideRow.value("recheckProgress"), QJsonValue(1.0));
    const auto metainfo = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["comment","creator","dateCreated","file-count","isPrivate","pieceCount","pieceSize"]}})");
    QCOMPARE(metainfo.value("result").toString(), QStringLiteral("success"));
    const auto metadata = metainfo.value("arguments").toObject().value("torrents").toArray().first().toObject();
    QCOMPARE(metadata, (QJsonObject{{"comment", "Generated comment"}, {"creator", "RPC fixture"}, {"dateCreated", 1700000106},
        {"file-count", 1}, {"isPrivate", false}, {"pieceCount", 8}, {"pieceSize", 16384}}));
    const auto metainfo2 = rpcResult(R"({"jsonrpc":"2.0","id":12,"method":"torrent_get","params":{"ids":[37],"format":"table","fields":["piece_size","date_created","is_private","file_count"]}})");
    QCOMPARE(metainfo2.value("id").toInt(), 12);
    const auto metadataTable = metainfo2.value("result").toObject().value("torrents").toArray();
    QCOMPARE(metadataTable, (QJsonArray{QJsonArray{"date_created", "file_count", "is_private", "piece_size"},
        QJsonArray{1700000106, 1, false, 16384}}));
    const auto currentStorage = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["addedDate","downloadDir"]}})");
    const QJsonObject originalStorage{{"addedDate", 1700000432}, {"downloadDir", fixture.payload}};
    QCOMPARE(currentStorage.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{originalStorage}));
    const auto archivedStorage = rpcResult(R"({"jsonrpc":"2.0","id":58,"method":"torrent_get","params":{"ids":[25,41],"format":"table","fields":["download_dir","added_date"]}})");
    const auto archivedStorageRows = archivedStorage.value("result").toObject().value("torrents").toArray();
    if (viewOnly) { QVERIFY(archivedStorageRows.empty()); }
    else {
      QCOMPARE(archivedStorageRows, (QJsonArray{QJsonArray{"added_date", "download_dir"},
          QJsonArray{1700000123, fixture.payload + QStringLiteral("/archived.bin")},
          QJsonArray{0, QJsonValue(QJsonValue::Null)}}));
      const auto unnamed = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[41],"fields":["addedDate","downloadDir"]}})");
      QCOMPARE(unnamed.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{QJsonObject{{"addedDate", 0}}}));
      qInfo("PASS original single-file directory, archive location and added dates in both RPC dialects");
    }
    const auto settings = rpcResult(R"({"method":"session-get","arguments":{"fields":["download-dir","incomplete-dir","peer-port","peer-port-random-on-start","encryption","download-queue-size","download-queue-enabled","peer-limit-global","peer-limit-per-torrent"]}})");
    QCOMPARE(settings.value("result").toString(), QStringLiteral("success"));
    const auto preferences = settings.value("arguments").toObject();
    QCOMPARE(preferences.value("download-dir").toString(), fixture.payload);
    QCOMPARE(preferences.value("incomplete-dir").toString(), fixture.payload);
    QCOMPARE(preferences.value("peer-port").toInt(), 42106);
    QCOMPARE(preferences.value("peer-port-random-on-start"), QJsonValue(true));
    QCOMPARE(preferences.value("encryption").toString(), saved ? QStringLiteral("required") : QStringLiteral("preferred"));
    QCOMPARE(preferences.value("download-queue-size").toInt(), 7);
    QCOMPARE(preferences.value("download-queue-enabled"), QJsonValue(true));
    QCOMPARE(preferences.value("peer-limit-global").toInt(), 400);
    QCOMPARE(preferences.value("peer-limit-per-torrent").toInt(), 50);
    const auto settings2 = rpcResult(R"({"jsonrpc":"2.0","id":11,"method":"session_get","params":{"fields":["peer_port","download_queue_size"]}})");
    QCOMPARE(settings2.value("id").toInt(), 11);
    QCOMPARE(settings2.value("result").toObject(), (QJsonObject{{"peer_port", 42106}, {"download_queue_size", 7}}));
    const auto unsupported = rpcResult(R"({"method":"session-get","arguments":{"fields":["rpc-password"]}})");
    QVERIFY(unsupported.value("result").toString() != QStringLiteral("success") && unsupported.value("arguments").isUndefined());
    const auto startPreference = [&] {
      const auto response = rpcResult(R"({"method":"session-get","arguments":{"fields":["start-added-torrents"]}})");
      test::require(response.value("result").toString() == u"success", "Read the current saved intake preference");
      return response.value("arguments").toObject().value("start-added-torrents");
    };
    QCOMPARE(startPreference(), QJsonValue(true));
    const QByteArray stopAdded = R"({"method":"session-set","arguments":{"start-added-torrents":false}})";
    if (saved && !viewOnly) {
      const auto changed = rpcResult(stopAdded);
      QCOMPARE(changed.value("result").toString(), QStringLiteral("success"));
      QCOMPARE(startPreference(), QJsonValue(false));
      const auto unrecognized = rpcResult(R"({"method":"session-set","arguments":{"start-added-torrents":true,"peer-port":9}})");
      QVERIFY(unrecognized.value("result").toString() != QStringLiteral("success"));
      QCOMPARE(startPreference(), QJsonValue(false));
      const auto changed2 = rpcResult(R"({"jsonrpc":"2.0","id":16,"method":"session_set","params":{"start_added_torrents":true}})");
      QCOMPARE(changed2.value("id").toInt(), 16);
      QVERIFY(changed2.value("result").isObject());
      QCOMPARE(startPreference(), QJsonValue(true));
    } else {
      QVERIFY(exchange(port, request(stopAdded, hasSession)).startsWith("HTTP/1.1 403 "));
      QCOMPARE(startPreference(), QJsonValue(true));
    }
    const auto limits = rpcResult(R"({"method":"session-get","arguments":{"fields":["active-queue-size","seed-queue-size","seed-queue-enabled","speed-limit-down","speed-limit-down-enabled","rename-partial-files"]}})");
    QCOMPARE(limits.value("result"), QJsonValue("success"));
    const auto configuredLimits = limits.value("arguments").toObject();
    QCOMPARE(configuredLimits.value("active-queue-size"), QJsonValue(9));
    QCOMPARE(configuredLimits.value("seed-queue-size"), QJsonValue(-2));
    QCOMPARE(configuredLimits.value("seed-queue-enabled"), QJsonValue(true));
    QCOMPARE(configuredLimits.value("speed-limit-down"), QJsonValue(saved ? 600 : 900));
    QCOMPARE(configuredLimits.value("speed-limit-down-enabled"), QJsonValue(!saved));
    QCOMPARE(configuredLimits.value("rename-partial-files"), QJsonValue(saved));
    const auto limits2 = rpcResult(R"({"jsonrpc":"2.0","id":15,"method":"session_get","params":{"fields":["active_queue_size","seed_queue_size","speed_limit_down","rename_partial_files"]}})");
    const auto rpc2Limits = limits2.value("result").toObject();
    QCOMPARE(rpc2Limits.value("active_queue_size"), configuredLimits.value("active-queue-size"));
    QCOMPARE(rpc2Limits.value("seed_queue_size"), configuredLimits.value("seed-queue-size"));
    QCOMPARE(rpc2Limits.value("speed_limit_down"), configuredLimits.value("speed-limit-down"));
    QCOMPARE(rpc2Limits.value("rename_partial_files"), configuredLimits.value("rename-partial-files"));

    const auto table = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"format":"TaBlE","fields":["name","id","totalSize","hashString"]}})");
    QCOMPARE(table.value("result").toString(), QStringLiteral("success"));
    const auto tableRows = table.value("arguments").toObject().value("torrents").toArray();
    QCOMPARE(tableRows, (QJsonArray{QJsonArray{"hashString", "id", "name", "totalSize"},
        QJsonArray{torrent.value("hashString"), torrent.value("id"), torrent.value("name"), torrent.value("totalSize")}}));
    const auto originalArchive = QFile::exists(fixture.profile + QStringLiteral("/dlarchive.config"));
    QVERIFY(originalArchive);
    const auto archiveBytes = test::read(fixture.profile + QStringLiteral("/dlarchive.config"));
    const auto all = rpcResult(R"({"method":"torrent-get","arguments":{"fields":["id","name","hashString","totalSize","comment","creator","dateCreated","file-count","isPrivate","pieceCount","pieceSize"]}})");
    QCOMPARE(all.value("result").toString(), QStringLiteral("success"));
    const auto inventory = all.value("arguments").toObject().value("torrents").toArray();
    QCOMPARE(inventory.size(), viewOnly ? 1 : 3);
    QCOMPARE(inventory.at(0).toObject().value("id"), QJsonValue(37));
    const auto archivedHash = QStringLiteral("6161616161616161616161616161616161616161");
    const auto archivedByHash = rpcResult(R"({"method":"torrent-get","arguments":{"ids":["6161616161616161616161616161616161616161"],"fields":["id","name","totalSize"]}})");
    const auto hashMatches = archivedByHash.value("arguments").toObject().value("torrents").toArray();
    QCOMPARE(hashMatches.size(), viewOnly ? 0 : 1);
    const auto archivedById = rpcResult(R"({"jsonrpc":"2.0","id":19,"method":"torrent_get","params":{"ids":[25,41],"format":"table","fields":["name","id","total_size","hash_string","file_count"]}})");
    const auto archivedTable = archivedById.value("result").toObject().value("torrents").toArray();
    if (viewOnly) {
      QVERIFY(archivedTable.isEmpty());
    } else {
      const auto archive = inventory.at(1).toObject();
      QCOMPARE(archive.value("id"), QJsonValue(25));
      QCOMPARE(archive.value("hashString"), QJsonValue(archivedHash));
      QCOMPARE(archive.value("totalSize"), QJsonValue(32768));
      QCOMPARE(archive.value("name"), QJsonValue(QStringLiteral("Generated Archived")));
      QCOMPARE(archive.value("comment"), QJsonValue(QStringLiteral("Download Archived")));
      QCOMPARE(archive.value("creator"), QJsonValue(QStringLiteral("")));
      QCOMPARE(archive.value("dateCreated"), QJsonValue(0));
      QCOMPARE(archive.value("file-count"), QJsonValue(1));
      QCOMPARE(archive.value("isPrivate"), QJsonValue(false));
      QCOMPARE(archive.value("pieceCount"), QJsonValue(1));
      QCOMPARE(archive.value("pieceSize"), QJsonValue(32768));
      QCOMPARE(hashMatches.at(0).toObject().value("id"), QJsonValue(25));
      const auto unnamed = inventory.at(2).toObject();
      QCOMPARE(unnamed.value("id"), QJsonValue(41));
      QVERIFY(!unnamed.contains("name"));
      QCOMPARE(unnamed.value("pieceSize"), QJsonValue(1));
      QCOMPARE(archivedTable, (QJsonArray{QJsonArray{"file_count", "hash_string", "id", "name", "total_size"},
          QJsonArray{1, archivedHash, 25, "Generated Archived", 32768},
          QJsonArray{0, "6262626262626262626262626262626262626262", 41, QJsonValue(QJsonValue::Null), 0}}));
    }
    const QByteArray recentIds = R"({"method":"torrent-get","arguments":{"ids":"recently-active","fields":["id"]}})";
    const auto recent = rpcResult(recentIds);
    QCOMPARE(recent.value("result"), QJsonValue("success"));
    QJsonArray expectedRecent{QJsonObject{{"id", 37}}};
    if (!viewOnly) {
      expectedRecent.push_back(QJsonObject{{"id", 25}});
      expectedRecent.push_back(QJsonObject{{"id", 41}});
    }
    QCOMPARE(recent.value("arguments").toObject().value("torrents"), QJsonValue(expectedRecent));

    const auto regular = rpcResult(R"({"method":"torrent-get","arguments":{"fields":["id","name"]}})");
    QCOMPARE(regular.value("arguments").toObject().value("torrents").toArray().size(), inventory.size());
    const auto unchanged = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_get","id":21,"params":{"ids":"recently_active","fields":["id"],"format":"table"}})");
    QCOMPARE(unchanged.value("result").toObject().value("torrents"), QJsonValue(QJsonArray{}));
    QVERIFY(!unchanged.value("result").toObject().contains("removed"));

    const QByteArray recentNames = R"({"method":"torrent-get","arguments":{"ids":"recently_active","fields":["id","name"]}})";
    const auto named = rpcResult(recentNames);
    QJsonArray expectedNamed{QJsonObject{{"id", 37}, {"name", torrent.value("name")}}};
    if (!viewOnly) { expectedNamed.push_back(QJsonObject{{"id", 25}, {"name", "Generated Archived"}}); }
    QCOMPARE(named.value("arguments").toObject().value("torrents"), QJsonValue(expectedNamed));
    QCOMPARE(rpcResult(recentNames).value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{}));

    const auto changedTable = rpcResult(R"({"method":"torrent-get","arguments":{"ids":"recently-active","fields":["id"],"format":"table"}})");
    QJsonArray expectedTable{QJsonArray{"id"}, QJsonArray{37}};
    if (!viewOnly) { expectedTable.push_back(QJsonArray{25}); }
    QCOMPARE(changedTable.value("arguments").toObject().value("torrents"), QJsonValue(expectedTable));
    QCOMPARE(rpcResult(recentIds).value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{}));
    qInfo("PASS recently-active session diff, ordinary reads and both spellings");

    QCOMPARE(test::read(fixture.profile + QStringLiteral("/dlarchive.config")), archiveBytes);
    const auto noMatch = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[38],"format":"table","fields":["id"]}})");
    QCOMPARE(noMatch.value("result").toString(), QStringLiteral("success"));
    QCOMPARE(noMatch.value("arguments").toObject().value("torrents").toArray().size(), 0);
    const auto rpc2 = rpcResult(R"({"jsonrpc":"2.0","id":8,"method":"torrent_get","params":{"ids":[37],"format":"table","fields":["name","id","total_size","hash_string"]}})");
    QCOMPARE(rpc2.value("id").toInt(), 8);
    const auto rpc2Rows = rpc2.value("result").toObject().value("torrents").toArray();
    QCOMPARE(rpc2Rows, (QJsonArray{QJsonArray{"hash_string", "id", "name", "total_size"}, tableRows.at(1)}));
    QTRY_VERIFY_WITH_TIMEOUT(!overall.isEmpty(), 6000);
    const auto stats = rpcResult(R"({"method":"session-stats","arguments":{"fields":["current-stats"]}})");
    QCOMPARE(stats.value("result").toString(), QStringLiteral("success"));
    const auto current = stats.value("arguments").toObject().value("current-stats").toObject();
    QCOMPARE(current.value("uploadedBytes").toInteger(-1), qint64{0});
    QCOMPARE(current.value("downloadedBytes").toInteger(-1), qint64{0});
    QCOMPARE(current.value("filesAdded").toInteger(-1), qint64{0});
    QCOMPARE(current.value("ratio").toDouble(), 1.0);
    QVERIFY(current.value("secondsActive").toInteger(-1) >= 0);
    const auto stats2 = rpcResult(R"({"jsonrpc":"2.0","id":9,"method":"session_stats","params":{"fields":["current_stats"]}})");
    QCOMPARE(stats2.value("id").toInt(), 9);
    const auto current2 = stats2.value("result").toObject().value("current_stats").toObject();
    QCOMPARE(current2.value("downloaded_bytes"), current.value("downloadedBytes"));
    QCOMPARE(current2.value("uploaded_bytes"), current.value("uploadedBytes"));
    QCOMPARE(current2.value("files_added"), current.value("filesAdded"));
    QVERIFY(current2.value("seconds_active").toInteger(-1) >= 0);
    const auto cumulative = rpcResult(R"({"method":"session-stats","arguments":{"fields":["current-stats","cumulative-stats"]}})");
    QCOMPARE(cumulative.value("result"), QJsonValue("success"));
    const auto both = cumulative.value("arguments").toObject();
    const auto lifetime = both.value("cumulative-stats").toObject();
    QVERIFY(lifetime.value("downloadedBytes").toInteger(-1) >= 999);
    QVERIFY(lifetime.value("uploadedBytes").toInteger(-1) >= 0);
    QVERIFY(lifetime.value("secondsActive").toInteger(-1) >= 0);
    QCOMPARE(lifetime.value("filesAdded"), QJsonValue(7));
    QCOMPARE(lifetime.value("sessionCount"), QJsonValue(9));
    QCOMPARE(both.value("current-stats").toObject().value("downloadedBytes"), QJsonValue(0));
    const auto stockStats = rpcResult(R"({"method":"session-stats"})");
    QCOMPARE(stockStats.value("result"), QJsonValue("success"));
    const auto stockTotals = stockStats.value("arguments").toObject();
    QCOMPARE(stockTotals.value("current-stats").toObject().value("downloadedBytes"), QJsonValue(0));
    QCOMPARE(stockTotals.value("cumulative-stats").toObject().value("sessionCount"), QJsonValue(9));
    {
      const auto previousVersion = QCoreApplication::applicationVersion();
      const auto restoreVersion = qScopeGuard([&] { QCoreApplication::setApplicationVersion(previousVersion); });
      QCoreApplication::setApplicationVersion(QStringLiteral("0.1.0"));
      const auto stockSession = rpcResult(R"({"method":"session-get"})");
      QCOMPARE(stockSession.value("result"), QJsonValue("success"));
      const auto preferences = stockSession.value("arguments").toObject();
      QVERIFY(preferences.value("start-added-torrents").isBool());
      QCOMPARE(preferences.value("version"), QJsonValue("0.1.0"));
      const auto rpc2 = rpcResult(R"({"jsonrpc":"2.0","id":8,"method":"session_get","params":{"fields":["version"]}})");
      QCOMPARE(rpc2.value("result").toObject().value("version"), QJsonValue("0.1.0 (a)"));
    }
    const auto cumulative2 = rpcResult(R"({"jsonrpc":"2.0","id":11,"method":"session_stats","params":{"fields":["cumulative_stats"]}})");
    const auto lifetime2 = cumulative2.value("result").toObject().value("cumulative_stats").toObject();
    QCOMPARE(lifetime2.value("downloaded_bytes"), lifetime.value("downloadedBytes"));
    QCOMPARE(lifetime2.value("uploaded_bytes"), lifetime.value("uploadedBytes"));
    QCOMPARE(lifetime2.value("files_added"), lifetime.value("filesAdded"));
    QCOMPARE(lifetime2.value("session_count"), lifetime.value("sessionCount"));
    const auto unavailable = rpcResult(R"({"method":"session-stats","arguments":{"fields":["unrecognized-stats"]}})");
    QVERIFY(unavailable.value("result").toString() != QStringLiteral("success"));
    const auto archiveStatus = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_get","id":53,"params":{"ids":[25],"fields":["status"]}})");
    const auto archivedActivity = archiveStatus.value("result").toObject().value("torrents").toArray();
    const QJsonObject stoppedActivity{{"status", 0}, {"status.biglybt", 70}};
    if (viewOnly) { QVERIFY(archivedActivity.isEmpty()); }
    else { QCOMPARE(archivedActivity, QJsonArray{stoppedActivity}); }
    const auto statusTable = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_get","id":54,"params":{"ids":[25],"fields":["status","id"],"format":"table"}})");
    const auto statusRows = statusTable.value("result").toObject().value("torrents").toArray();
    if (viewOnly) { QVERIFY(statusRows.isEmpty()); }
    else { QCOMPARE(statusRows, (QJsonArray{QJsonArray{"id", "status.biglybt", "status"}, QJsonArray{25, 70, 0}})); }

    const auto totals = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["downloadedEver","uploadedEver","rateDownload","rateUpload"]}})");
    const QJsonObject expectedTotals{{"downloadedEver", 321}, {"uploadedEver", 654}, {"rateDownload", 0}, {"rateUpload", 0}};
    QCOMPARE(totals.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{expectedTotals}));
    const auto archiveTransfer = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_get","id":55,"params":{"ids":[25],"fields":["downloaded_ever","uploaded_ever","rate_download","rate_upload"],"format":"table"}})");
    const auto archiveTransferRows = archiveTransfer.value("result").toObject().value("torrents").toArray();
    if (viewOnly) { QVERIFY(archiveTransferRows.isEmpty()); }
    else { QCOMPARE(archiveTransferRows, (QJsonArray{
        QJsonArray{"downloaded_ever", "rate_download", "rate_upload", "uploaded_ever"}, QJsonArray{0, 0, 0, 0}})); }

    const auto savedLimits = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["downloadLimit","downloadLimited","uploadLimit","uploadLimited"]}})");
    const QJsonObject expectedLimits{{"downloadLimit", viewOnly ? -1 : 64}, {"downloadLimited", !viewOnly},
        {"uploadLimit", 1}, {"uploadLimited", true}};
    QCOMPARE(savedLimits.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{expectedLimits}));
    const auto archiveLimits = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_get","id":72,"params":{"ids":[25],"fields":["download_limit","download_limited","upload_limit","upload_limited"]}})");
    const QJsonObject expectedArchiveLimits{{"download_limit", 0}, {"download_limited", false},
        {"upload_limit", 0}, {"upload_limited", false}};
    const auto archiveLimitRows = archiveLimits.value("result").toObject().value("torrents");
    QCOMPARE(archiveLimitRows, QJsonValue(viewOnly ? QJsonArray{} : QJsonArray{expectedArchiveLimits}));

    const auto archiveStats = rpcResult(R"({"jsonrpc":"2.0","id":68,"method":"torrent_get","params":{"ids":[25,41],"fields":["file_stats"],"format":"table"}})");
    const QJsonArray archivedFiles{QJsonObject{{"bytes_completed", 64}, {"priority", 0}, {"wanted", true}}};
    const auto archiveStatsRows = archiveStats.value("result").toObject().value("torrents").toArray();
    if (viewOnly) { QVERIFY(archiveStatsRows.empty()); }
    else {
      QCOMPARE(archiveStatsRows, (QJsonArray{QJsonArray{"file_stats"}, QJsonArray{archivedFiles}, QJsonArray{QJsonArray{}}}));
    }
    const auto archiveProgress = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[25],"fields":["sizeWhenDone","leftUntilDone","percentDone"]}})");
    const auto expectedArchiveProgress = viewOnly ? QJsonArray{} :
        QJsonArray{QJsonObject{{"sizeWhenDone", 32768}, {"leftUntilDone", 0}, {"percentDone", 1}}};
    QCOMPARE(archiveProgress.value("arguments").toObject().value("torrents"), QJsonValue(expectedArchiveProgress));

    const auto savedQueue = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["isForced","queuePosition"]}})");
    const QJsonObject expectedQueue{{"isForced", false}, {"queuePosition", 1}};
    QCOMPARE(savedQueue.value("arguments").toObject().value("torrents"), QJsonValue(QJsonArray{expectedQueue}));
    const auto archivedQueue = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_get","id":56,"params":{"ids":[25],"fields":["is_forced","queue_position"],"format":"table"}})");
    const auto archiveQueueRows = archivedQueue.value("result").toObject().value("torrents").toArray();
    if (viewOnly) { QVERIFY(archiveQueueRows.isEmpty()); }
    else {
      QCOMPARE(archiveQueueRows, (QJsonArray{QJsonArray{"is_forced", "queue_position"},
          QJsonArray{QJsonValue(QJsonValue::Null), 0}}));
      const auto objectArchive = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[25],"fields":["isForced","queuePosition"]}})");
      QCOMPARE(objectArchive.value("arguments").toObject().value("torrents"),
          QJsonValue(QJsonArray{QJsonObject{{"queuePosition", 0}}}));
    }
    const auto reportedForce = [&] {
      const auto value = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_get","id":57,"params":{"ids":[37],"fields":["is_forced"]}})");
      const auto torrents = value.value("result").toObject().value("torrents").toArray();
      return torrents.size() == 1 ? torrents.first().toObject().value("is_forced") : QJsonValue{};
    };

    const QByteArray startTorrent = R"({"method":"torrent-start","arguments":{"ids":[37]},"tag":30})";
    const QByteArray forceTorrent = R"({"method":"torrent-start-now","arguments":{"ids":[37]},"tag":34})";
    const QByteArray stopTorrent = R"({"method":"torrent-stop","arguments":{"ids":[37]},"tag":31})";
    const QByteArray reannounceTorrent = R"({"method":"torrent-reannounce","arguments":{"ids":[37]},"tag":32})";
    if (saved && !viewOnly) {
      const QByteArray pollTransfer = R"({"method":"torrent-get","arguments":{"ids":"recently-active","fields":["id","downloadedEver","uploadedEver"]}})";
      const auto recentTransfer = [&] { return rpcResult(pollTransfer).value("arguments").toObject().value("torrents").toArray(); };
      QCOMPARE(recentTransfer(), (QJsonArray{
          QJsonObject{{"id", 37}, {"downloadedEver", 321}, {"uploadedEver", 654}},
          QJsonObject{{"id", 25}, {"downloadedEver", 0}, {"uploadedEver", 0}},
          QJsonObject{{"id", 41}, {"downloadedEver", 0}, {"uploadedEver", 0}}}));
      QVERIFY(recentTransfer().isEmpty());
      const QByteArray pollActivity = R"({"method":"torrent-get","arguments":{"ids":"recently-active","fields":["id","status"]}})";
      const auto recentActivity = [&] { return rpcResult(pollActivity).value("arguments").toObject().value("torrents").toArray(); };
      QCOMPARE(recentActivity(), (QJsonArray{QJsonObject{{"id", 37}, {"status", 0}, {"status.biglybt", 70}},
          QJsonObject{{"id", 25}, {"status", 0}, {"status.biglybt", 70}},
          QJsonObject{{"id", 41}, {"status", 0}, {"status.biglybt", 70}}}));
      QVERIFY(recentActivity().isEmpty());
      const auto withoutExplicitIds = rpcResult(R"({"method":"torrent-start","arguments":{"ids":"recently-active"}})");
      QVERIFY(withoutExplicitIds.value("result") != QJsonValue("success"));
      const auto archiveStart = rpcResult(R"({"method":"torrent-start","arguments":{"ids":[25]}})");
      QVERIFY(archiveStart.value("result") != QJsonValue("success"));
      const auto started = rpcResult(R"({"method":"torrent-start-all","tag":30})");
      QCOMPARE(started.value("tag"), QJsonValue(30));
      QCOMPARE(started.value("result"), QJsonValue("success"));
      const auto canStop = [&] {
        const auto current = qvariant_cast<ui::Presentation>(rows.last().at(0));
        return current && current->items.size() == 1 &&
            (current->items.front().actionMask & ui::downloadActionBit(core::DownloadAction::Stop));
      };
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && canStop(), 12000);
      const auto announced = rpcResult(reannounceTorrent);
      QCOMPARE(announced.value("tag"), QJsonValue(32));
      QCOMPARE(announced.value("result"), QJsonValue("success"));
      const auto archiveAnnounce = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_reannounce","id":62,"params":{"ids":[25]}})");
      QCOMPARE(archiveAnnounce.value("id"), QJsonValue(62));
      QVERIFY(archiveAnnounce.value("result").isObject());
      const auto announceAll = rpcResult(R"({"method":"torrent-reannounce","arguments":{}})");
      QVERIFY(announceAll.value("result") != QJsonValue("success"));
      const auto repeatedStart = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_start","id":33,"params":{"ids":[37]}})");
      QCOMPARE(repeatedStart.value("id"), QJsonValue(33));
      QVERIFY2(repeatedStart.value("result").isObject(),
          QJsonDocument(repeatedStart).toJson(QJsonDocument::Compact).constData());
      const auto missing = rpcResult(R"({"method":"torrent-stop","arguments":{}})");
      QVERIFY(missing.value("result").toString() != QStringLiteral("success"));
      QCOMPARE(rpcResult(R"({"method":"torrent-stop","arguments":{"ids":[25]}})").value("result"), QJsonValue("success"));
      QVERIFY(canStop());
      const auto activeChange = [&] {
        const auto changes = recentActivity();
        if (changes.size() != 1) { return false; }
        const auto row = changes.first().toObject();
        return row.value("id") == QJsonValue(37) &&
            ((row.value("status") == QJsonValue(4) && row.value("status.biglybt") == QJsonValue(50)) ||
             (row.value("status") == QJsonValue(6) && row.value("status.biglybt") == QJsonValue(60)));
      };
      bool activeChangeObserved = false;
      QTRY_VERIFY_WITH_TIMEOUT((activeChangeObserved = activeChangeObserved || activeChange()), 14000);
      const auto transferred = [&] {
        const auto current = rpcResult(R"({"method":"torrent-get","arguments":{"ids":[37],"fields":["downloadedEver","uploadedEver","rateDownload","rateUpload"]}})");
        const auto rows = current.value("arguments").toObject().value("torrents").toArray();
        if (rows.size() != 1) { return false; }
        const auto row = rows.first().toObject();
        return row.value("downloadedEver").toInteger() > 321 &&
            row.value("uploadedEver").toInteger() == 654;
      };
      bool transferObserved = false;
      QTRY_VERIFY_WITH_TIMEOUT((transferObserved = transferObserved || transferred()), 14000);
      const auto actualLimits = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_get","id":73,"params":{"ids":[37],"fields":["download_limit","download_limited","upload_limit","upload_limited"]}})");
      const QJsonObject expectedLiveLimits{{"download_limit", 64}, {"download_limited", true},
          {"upload_limit", 1}, {"upload_limited", true}};
      QCOMPARE(actualLimits.value("result").toObject().value("torrents"), QJsonValue(QJsonArray{expectedLiveLimits}));
      qInfo("PASS original torrent rate limits over saved, current and archived RPC");
      qInfo("PASS per-torrent original payload totals include actual loopback transfer");

      const auto stopped = rpcResult(R"({"jsonrpc":"2.0","id":31,"method":"torrent_stop_all"})");
      QCOMPARE(stopped.value("id"), QJsonValue(31));
      QCOMPARE(stopped.value("result"), QJsonValue(QJsonObject{}));
      QTRY_VERIFY_WITH_TIMEOUT(!canStop(), 12000);
      const auto stoppedAgain = [&] {
        const auto changes = recentActivity();
        return changes == QJsonArray{QJsonObject{{"id", 37}, {"status", 0}, {"status.biglybt", 70}}};
      };
      bool stoppedChangeObserved = false;
      QTRY_VERIFY_WITH_TIMEOUT((stoppedChangeObserved = stoppedChangeObserved || stoppedAgain()), 12000);
      qInfo("PASS live torrent activity changes through recently-active with stable archived rows");
      const auto repeated = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_stop","id":32,"params":{"ids":[37]}})");
      QCOMPARE(repeated.value("id"), QJsonValue(32));
      QVERIFY2(repeated.value("result").isObject(), QJsonDocument(repeated).toJson(QJsonDocument::Compact).constData());

      const auto canForce = [&] {
        const auto current = qvariant_cast<ui::Presentation>(rows.last().at(0));
        return current && current->items.size() == 1 &&
            (current->items.front().actionMask & ui::downloadActionBit(core::DownloadAction::ForceStart));
      };
      const auto forcedOnDisk = [&]() -> std::optional<bool> {
        const auto path = fixture.profile + QStringLiteral("/downloads.config");
        const auto source = core::Document::parse(test::read(path).toStdString());
        if (!source) { return std::nullopt; }
        const auto library = core::readLibrary(*source);
        if (!library || library->downloads.size() != 1) { return std::nullopt; }
        return library->downloads.front().forceStart;
      };
      QTRY_VERIFY_WITH_TIMEOUT(canForce(), 12000);
      QVERIFY(forcedOnDisk() == std::optional{false});
      const auto archiveForce = rpcResult(R"({"method":"torrent-start-now","arguments":{"ids":[25]}})");
      QVERIFY(archiveForce.value("result") != QJsonValue("success"));
      const auto forced = rpcResult(forceTorrent);
      QCOMPARE(forced.value("tag"), QJsonValue(34));
      QVERIFY2(forced.value("result") == QJsonValue("success"), QJsonDocument(forced).toJson(QJsonDocument::Compact).constData());
      QTRY_VERIFY_WITH_TIMEOUT(canStop() && forcedOnDisk() == std::optional{true}, 12000);
      QCOMPARE(reportedForce(), QJsonValue(true));
      const auto repeatedForce = rpcResult(R"({"jsonrpc":"2.0","method":"torrent_start_now","id":35,"params":{"ids":[37]}})");
      QCOMPARE(repeatedForce.value("id"), QJsonValue(35));
      QVERIFY2(repeatedForce.value("result").isObject(), QJsonDocument(repeatedForce).toJson(QJsonDocument::Compact).constData());
      QCOMPARE(rpcResult(stopTorrent).value("result"), QJsonValue("success"));
      QTRY_VERIFY_WITH_TIMEOUT(!canStop() && forcedOnDisk() == std::optional{false}, 12000);
      QTRY_COMPARE_WITH_TIMEOUT(reportedForce(), QJsonValue(false), 12000);
      qInfo("PASS original queue position and force flag through saved, active and archive RPC paths");
      qInfo("PASS forced local RPC start persists original intent and repeat or stop uses the selected torrent");
    } else {
      QVERIFY(exchange(port, request(startTorrent, hasSession)).startsWith("HTTP/1.1 403 "));
      QVERIFY(exchange(port, request(forceTorrent, hasSession)).startsWith("HTTP/1.1 403 "));
      QVERIFY(exchange(port, request(stopTorrent, hasSession)).startsWith("HTTP/1.1 403 "));
      QVERIFY(exchange(port, request(reannounceTorrent, hasSession)).startsWith("HTTP/1.1 403 "));
      const QByteArray move = R"({"method":"queue-move-up","arguments":{"ids":[37]}})";
      QVERIFY(exchange(port, request(move, hasSession)).startsWith("HTTP/1.1 403 "));
    }

    if (!saved) {
      ui::LibraryModel model;
      QVERIFY(model.apply(qvariant_cast<ui::Presentation>(rows.last().at(0))));
      const auto target = model.targetAt(0);
      QVERIFY(target && bridge.continueDownload(*target));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(), 20000);
      const auto downloadTotal = [&] {
        const auto stat = rpcResult(R"({"method":"session-stats","arguments":{"fields":["current-stats"]}})");
        return stat.value("arguments").toObject().value("current-stats").toObject().value("downloadedBytes").toInteger(-1);
      };
      QTRY_VERIFY_WITH_TIMEOUT(downloadTotal() >= test::OwnedEngineFixture::PayloadBytes, 12000);
      QVERIFY(fixture.intact());
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 20000);
    auto reopened = storage::ProfileLease::acquire(fixture.native());
    QVERIFY(reopened);
    const auto persisted = storage::ConfigFile::load(*reopened, "biglybt.config");
    QVERIFY(persisted && persisted->recoverySource() == storage::RecoverySource::Primary);
    const auto* start = persisted->document().find("Default Start Torrents Stopped");
    if (saved && !viewOnly) {
      QVERIFY(start && start->type == core::Node::Type::Integer && start->integer == 0);
      const auto* opaque = persisted->document().find("opaque.rpc.fixture");
      QVERIFY(opaque && opaque->bytes == "retained");
      const auto current = storage::readLibraryView(*reopened);
      QVERIFY(current && current->items.size() == 1);
      QCOMPARE(current->items.front().saved.startup, core::StartupState::Stopped);
      QCOMPARE(test::read(fixture.profile + QStringLiteral("/dlarchive.config")), archiveBytes);
    } else {
      QVERIFY(!start);
    }
    QTcpSocket stopped;
    stopped.setProxy(QNetworkProxy::NoProxy);
    stopped.connectToHost(QHostAddress::LocalHost, port);
    QTRY_VERIFY_WITH_TIMEOUT(stopped.error() == QAbstractSocket::ConnectionRefusedError, 4000);
  }
};

QTEST_MAIN(LocalRpcHostTests)
#include "local_rpc_host_tests.moc"
