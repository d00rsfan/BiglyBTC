// SPDX-License-Identifier: GPL-2.0-or-later
#include "pex_reporter_fixture.hpp"

#include <QTcpServer>
#include <QTcpSocket>
#include <QtEndian>
#include <QtTest>
#include <libtorrent/extensions.hpp>
#include <libtorrent/peer_info.hpp>

#include <atomic>
#include <iostream>
#include <ranges>

namespace {
namespace lt = libtorrent;
using biglybtc::test::require;
using namespace biglybtc::test::pex_fixture;

class PexReports final : public lt::torrent_plugin {
public:
  std::atomic<int> accepted{0};

private:
  void on_add_peer(const lt::tcp::endpoint&, lt::peer_source_flags_t source,
      lt::add_peer_flags_t flags) override {
    if ((source & lt::peer_info::pex) && !(flags & filtered)) { ++accepted; }
  }
};


}

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  try {
    biglybtc::test::OwnedEngineFixture fixture(false);
    auto settings = biglybtc::test::localSettings();
    settings.set_bool(lt::settings_pack::enable_outgoing_tcp, false);
    settings.set_bool(lt::settings_pack::allow_multiple_connections_per_ip, true);
    lt::session session(settings);
    const auto metadata = biglybtc::test::read(fixture.stateFile);
    lt::add_torrent_params params;
    params.ti = std::make_shared<lt::torrent_info>(lt::span<const char>(metadata.constData(), metadata.size()), lt::from_span);
    require(!params.ti->priv(), "PEX fixture must be public");
    params.save_path = fixture.payload.toStdString();
    params.flags &= ~(lt::torrent_flags::auto_managed | lt::torrent_flags::paused);
    auto reports = std::make_shared<PexReports>();
    params.extensions.push_back([reports](const lt::torrent_handle&, lt::client_data_t) { return reports; });
    const auto ready = session.add_torrent(params);
    require(QTest::qWaitFor([&] {
      return session.listen_port() && ready.status().state == lt::torrent_status::downloading;
    }, 5000), "Wait for the generated torrent and loopback listener");
    const auto observe = [&] { return ready.get_biglybtc_pex_observation_v2(200); };
    const auto empty = observe();
    require(empty.valid && empty.enabled && empty.connected == 0 && empty.advertised == 0 && empty.selected == 0,
        "A fresh public torrent exposes a zero PEX observation");
    require(!ready.get_biglybtc_pex_observation_v2(-1).valid && !ready.get_biglybtc_pex_observation_v2(20001).valid,
        "Reject visit limits outside the supported range");

    QTcpSocket reporter;
    const auto v1 = ready.info_hashes().v1;
    const QByteArray hash(v1.data(), v1.size());
    const int pexId = openReporter(reporter, session.listen_port(), hash, "-TC0001-PexReadProbe");

    QTcpServer candidate;
    require(candidate.listen(QHostAddress::LocalHost, 0), "Own the advertised endpoint");
    QByteArray address("\x7f\x00\x00\x01\x00\x00", 6);
    qToBigEndian<quint16>(candidate.serverPort(), address.data() + 4);
    lt::entry add;
    add["added"] = address.toStdString();
    add["added.f"] = std::string(1, '\0');
    reporter.write(extended(pexId, add));
    const bool accepted = QTest::qWaitFor([&] {
      return reports->accepted == 1 && ready.status().connect_candidates == 1;
    }, 4000);
    std::cout << "after advertisement callbacks=" << reports->accepted << " peers=" << ready.status().num_peers
        << " pending_candidates=" << ready.status().connect_candidates << '\n';
    require(accepted, "The received PEX advertisement enters the native candidate list");
    const auto advertised = observe();
    require(advertised.valid && advertised.enabled && advertised.connected == 1 && advertised.advertised == 1 &&
        advertised.selected == 0 && advertised.pending == 0 && advertised.other_connect_candidates == 0, "Sample the reporter's live PEX data");
    auto incomplete = ready.get_biglybtc_pex_observation_v2(1 + ready.status().list_peers);
    require(!incomplete.valid && incomplete.advertised == 0 && incomplete.connected == 0,
        "Refuse a partial observation when the budget has no room for the advertisement");
    std::cout << "live_reporter=1 advertised=1 selected=0 other=0 partial_observation=refused\n";

    ready.set_flags(lt::torrent_flags::disable_pex);
    require(QTest::qWaitFor([&] { return !observe().enabled; }, 4000), "Observe a disabled PEX source");
    ready.unset_flags(lt::torrent_flags::disable_pex);
    require(QTest::qWaitFor([&] { return observe().enabled; }, 4000), "Observe the current source permission");

    QTcpSocket second;
    const int secondPexId = openReporter(second, session.listen_port(), hash, "-TC0002-PexReadProbe");
    second.write(extended(secondPexId, add));
    require(QTest::qWaitFor([&] {
      const auto current = observe();
      return reports->accepted == 2 && current.valid && current.connected == 2 && current.advertised == 1;
    }, 4000), "Both reporters contribute one distinct advertised endpoint");
    require(QTest::qWaitFor([&] { return observe().pending == 1; }, 12000),
        "Refresh the display count from the deduplicated advertisements");
    std::cout << "duplicate_reporters connected=2 advertised=1 pending=1\n";

    lt::entry drop;
    drop["dropped"] = address.toStdString();
    reporter.write(extended(pexId, drop) + frame(QByteArray(1, char(2))));
    require(QTest::qWaitFor([&] {
      std::vector<lt::peer_info> peers;
      ready.get_peer_info(peers);
      return std::ranges::any_of(peers, [](const auto& peer) { return bool(peer.flags & lt::peer_info::remote_interested); });
    }, 4000), "The SDK processed the withdrawal before its following interested message");
    require(reports->accepted == 2 && ready.status().connect_candidates == 1, "Withdrawal leaves the native candidate available");
    const auto withdrawn = observe();
    require(withdrawn.valid && withdrawn.connected == 2 && withdrawn.advertised == 1 && withdrawn.selected == 0,
        "The second report remains after the first reporter withdraws");
    std::cout << "one_withdrawal connected=2 advertised=1\n";

    second.abort();
    require(QTest::qWaitFor([&] {
      const auto current = observe();
      return current.valid && current.connected == 1 && current.advertised == 0;
    }, 4000), "The last advertisement disappears when its reporter disconnects");
    require(observe().pending == 1, "The display count is sampled independently of the live advertisements");
    std::cout << "last_reporter_disconnected advertised=0 pending=1 native_candidates=" << ready.status().connect_candidates << '\n';

    reporter.abort();
    require(QTest::qWaitFor([&] { return ready.status().num_peers == 0; }, 4000), "Retire the PEX reporter");
    require(ready.status().connect_candidates >= 1 && !candidate.hasPendingConnections(), "The candidate survives reporter loss without a connection");
    require(observe().valid && observe().connected == 0 && observe().advertised == 0,
        "The reporter is absent from the snapshot");

    lt::settings_pack allowConnect;
    allowConnect.set_bool(lt::settings_pack::enable_outgoing_tcp, true);
    session.apply_settings(allowConnect);
    require(QTest::qWaitFor([&] { return candidate.hasPendingConnections() && observe().selected == 1; }, 9000),
        "The native scheduler selected the PEX-origin candidate");
    std::cout << "native_selection advertised=0 selected=1\n";

    QTcpServer regular;
    require(regular.listen(QHostAddress::LocalHost, 0), "Own the regular discovery endpoint");
    QTcpSocket* regularConnection = nullptr;
    session.apply_settings(settings);
    ready.connect_peer({lt::make_address("127.0.0.1"), regular.serverPort()}, lt::peer_info::tracker);
    require(QTest::qWaitFor([&] { return observe().other_connect_candidates == 1; }, 4000),
        "Count the regular discovery separately while outgoing TCP is disabled");
    session.apply_settings(allowConnect);
    require(QTest::qWaitFor([&] {
      if (!regularConnection && regular.hasPendingConnections()) regularConnection = regular.nextPendingConnection();
      return regularConnection && observe().other_connect_candidates == 0;
    }, 9000), "The normal candidate leaves the pending list on selection");
    require(observe().selected == 1, "The regular candidate does not increment PEX selections");
    std::cout << "regular_selection other=0 selected=1\n";

    QTcpServer overlap;
    require(overlap.listen(QHostAddress::LocalHost, 0), "Own the endpoint discovered through both sources");
    session.apply_settings(settings);
    ready.connect_peer({lt::make_address("127.0.0.1"), overlap.serverPort()}, lt::peer_info::tracker);
    require(QTest::qWaitFor([&] { return observe().other_connect_candidates == 1; }, 4000),
        "Observe the provisional regular candidate before a PEX reporter arrives");

    QTcpSocket overlapReporter;
    const int overlapPexId = openReporter(overlapReporter, session.listen_port(), hash, "-TC0003-PexReadProbe");
    qToBigEndian<quint16>(overlap.serverPort(), address.data() + 4);
    add["added"] = address.toStdString();
    overlapReporter.write(extended(overlapPexId, add));
    require(QTest::qWaitFor([&] {
      const auto current = observe();
      return current.valid && current.advertised == 1 && current.other_connect_candidates == 1
          && ready.status().connect_candidates == 1;
    }, 4000), "The regular discovery and live report refer to one native candidate");
    std::cout << "overlapping_sources advertised=1 other=1 native_candidates=1\n";

    session.apply_settings(allowConnect);
    require(QTest::qWaitFor([&] {
      const auto current = observe();
      return overlap.hasPendingConnections() && current.valid && current.advertised == 1
          && current.other_connect_candidates == 0 && current.selected == 1;
    }, 9000), "Selecting the shared endpoint consumes the native candidate and keeps the live report");
    std::cout << "overlapping_selection advertised=1 other=0 selected=1\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
