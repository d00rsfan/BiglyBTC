#include "session_bridge.hpp"
#include "library_window.hpp"
#include "owned_engine_fixture.hpp"
#include "persistent_api_faults.hpp"
#include "profile.hpp"
#include "torrent_options.hpp"
#include "biglybtc/file_policy.hpp"
#include "file_policy_commands.hpp"
#include "original_file_io.hpp"

#include <QApplication>
#include <zlib.h>
#include <QCryptographicHash>
#include <QFile>
#include <array>
#include <QAction>
#include <QContextMenuEvent>
#include <QMenu>
#include <QMenuBar>
#include <QSortFilterProxyModel>
#include <QTimer>
#include <QTableView>
#include <QPointer>
#include <QSignalSpy>
#include <QtTest>

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {
using namespace biglybtc;
using Action = core::DownloadAction;
namespace lt = libtorrent;

core::Document parse(const QByteArray& raw) {
  auto result = core::Document::parse(raw.toStdString(), storage::compatibleConfigLimits());
  test::require(result.has_value(), "Cannot parse generated command fixture");
  return std::move(*result);
}
std::string encoded(const core::Node& value) {
  auto result = core::encodeValue(value, storage::compatibleConfigLimits());
  test::require(result.has_value(), "Cannot encode generated command subtree");
  return std::move(*result);
}
std::string bytes(const QString& value) {
  const auto raw = value.toUtf8();
  return std::to_string(raw.size()) + ':' + raw.toStdString();
}
QString hashText(const core::TorrentHash& hash) { return QString::fromStdString(hash.hex()); }
QString inventoryPath(const test::OwnedEngineFixture& fixture) {
  return fixture.profile + QStringLiteral("/downloads.config");
}
void editRow(test::OwnedEngineFixture& fixture, std::size_t index,
    std::initializer_list<std::pair<std::string_view, std::string>> fields) {
  auto document = parse(test::read(inventoryPath(fixture)));
  const auto* list = document.find("downloads");
  test::require(list && index < list->children.size(), "Missing generated command row");
  auto row = core::Document::parse(encoded(list->children[index]), storage::compatibleConfigLimits());
  test::require(row.has_value(), "Cannot own generated command row");
  for (const auto& [key, value] : fields) {
    test::require(row->replaceValue(key, value).has_value(), "Cannot edit generated command row");
  }
  std::string replacement = "l";
  for (std::size_t i = 0; i < list->children.size(); ++i) {
    replacement += i == index ? row->serialize() : encoded(list->children[i]);
  }
  replacement += 'e';
  test::require(document.replaceValue("downloads", replacement).has_value(), "Cannot replace generated command list");
  test::write(inventoryPath(fixture), QByteArray::fromStdString(document.serialize()));
}
// Only generated client files are merged; each fixture's real seed remains
// isolated in its original generated root. No ordinary profile is opened.
void appendMultifile(test::OwnedEngineFixture& first, const test::OwnedEngineFixture& second) {
  for (const auto& file : second.files) {
    const auto path = first.payload + '/' + file.relative;
    test::write(path, QByteArray(file.expected.size(), '\0'));
    auto imported = file;
    test::require(::stat(path.toStdString().c_str(), &imported.before) == 0, "Cannot stat imported generated payload");
    first.files.push_back(std::move(imported));
  }
  const auto state = first.profile + QStringLiteral("/active/") + hashText(*second.hash) + QStringLiteral(".dat");
  test::write(state, test::read(second.stateFile));
  auto a = parse(test::read(inventoryPath(first)));
  auto b = parse(test::read(inventoryPath(second)));
  auto row = core::Document::parse(encoded(b.find("downloads")->children.at(0)), storage::compatibleConfigLimits());
  test::require(row.has_value(), "Cannot own second generated download");
  test::require(row->replaceValue("save_dir", bytes(first.payload)).has_value(), "Cannot bind generated save root");
  test::require(row->replaceValue("torrent", bytes(state)).has_value(), "Cannot bind generated state");
  test::require(a.replaceValue("downloads", "l" + encoded(a.find("downloads")->children.at(0))
      + row->serialize() + 'e').has_value(), "Cannot merge generated command profile");
  test::write(inventoryPath(first), QByteArray::fromStdString(a.serialize()));
  editRow(first, 0, {{"state", "i70e"}, {"position", "i1e"}, {"maxdl", "i16384e"},
      {"opaque.command", "li-8e3:rawe"}});
  editRow(first, 1, {{"state", "i70e"}, {"position", "i2e"}, {"maxdl", "i16384e"},
      {"opaque.command", "li-9e3:rawe"}});
}

// One explicit loopback listener serves BOTH distinct hashes. The Bridge has
// one owned peer port, so two unrelated seed ports would not prove hash routing.
class MixedPartialPeer final {
public:
  MixedPartialPeer(const test::OwnedEngineFixture& first, const test::OwnedEngineFixture& second,
                   bool reservePiece = false)
      : session_(test::localSettings()) {
    if (reservePiece) {
      // Use a separate seed directory. The original fixture has a live
      // libtorrent session with its own file handles.
      // appendMultifile also adds the second torrent's files to first.
      const auto& single = first.files.front();
      test::require(single.expected.size() == test::OwnedEngineFixture::PayloadBytes, "Expected one full generated file");
      auto initial = single.expected;
      reservedFirst_ = initial.mid(initial.size() - 2 * PieceBytes, PieceBytes);
      std::fill(initial.end() - 2 * PieceBytes, initial.end(), '\0');
      test::write(first.root.path() + "/mixed-seed/" + single.relative, initial);
      for (const auto& file : second.files) {
        auto data = file.expected;
        if (&file == &second.files.back()) {
          test::require(data.size() >= 2 * PieceBytes, "Need two final pieces in second fixture");
          reserved_ = data.mid(data.size() - 2 * PieceBytes, PieceBytes);
          std::fill(data.end() - 2 * PieceBytes, data.end(), '\0');
        }
        test::write(second.root.path() + "/mixed-seed/" + file.relative, data);
      }
    }
    for (const auto* fixture : {&first, &second}) {
      const auto raw = test::read(fixture->stateFile); lt::error_code error;
      auto metadata = std::make_shared<lt::torrent_info>(
          lt::span<const char>(raw.constData(), static_cast<std::size_t>(raw.size())), error, lt::from_span);
      test::require(!error, "Cannot parse generated mixed peer metadata");
      metadata->clear_trackers();
      lt::add_torrent_params options; options.ti = std::move(metadata);
      const auto folder = reservePiece ? "/mixed-seed" : "/seed";
      options.save_path = (fixture->root.path() + folder).toStdString();
      options.flags &= ~(lt::torrent_flags::paused | lt::torrent_flags::auto_managed);
      options.flags |= lt::torrent_flags::disable_dht | lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_pex;
      auto handle = session_.add_torrent(std::move(options), error);
      test::require(!error && handle.is_valid(), "Cannot add generated mixed peer torrent");
      handles_.push_back(std::move(handle));
    }
  }
  bool ready() const {
    return session_.listen_port() != 0 && std::ranges::all_of(handles_, [this](const auto& handle) {
      const auto status = handle.status();
      return status.state != lt::torrent_status::checking_files
          && status.state != lt::torrent_status::checking_resume_data
          && status.num_pieces == Pieces - 1 - int(!reserved_.isEmpty())
          && !status.is_seeding;
    });
  }
  unsigned short port() const { return session_.listen_port(); }
  static QByteArray penultimate(const test::OwnedEngineFixture& owner,
                                const test::OwnedEngineFixture& source, bool single) {
    const auto& file = single ? source.files.front() : source.files.back();
    const auto bytes = test::read(owner.payload + '/' + file.relative);
    return bytes.mid(file.expected.size() - 2 * PieceBytes, PieceBytes);
  }
  static constexpr int PieceBytes = 16384;
  static constexpr int Pieces = test::OwnedEngineFixture::PayloadBytes / PieceBytes;
  void releasePenultimate() {
    test::require(reserved_.size() == PieceBytes, "Missing reserved piece");
    test::require(reservedFirst_.size() == PieceBytes, "Missing reserved single-file piece");
    handles_.front().add_piece(lt::piece_index_t{Pieces - 2},
        std::vector<char>(reservedFirst_.begin(), reservedFirst_.end()));
    reservedFirst_.clear();
    handles_.back().add_piece(lt::piece_index_t{Pieces - 2},
        std::vector<char>(reserved_.begin(), reserved_.end()));
    reserved_.clear();
  }
private:
  QByteArray reservedFirst_, reserved_;
  lt::session session_;
  std::vector<lt::torrent_handle> handles_;
};

ui::Presentation latest(const QSignalSpy& snapshots) {
  return snapshots.isEmpty() ? ui::Presentation{} : qvariant_cast<ui::Presentation>(snapshots.last().at(0));
}
const ui::LibraryItem& item(const ui::Presentation& snapshot, const QString& hash) {
  test::require(static_cast<bool>(snapshot), "Missing library presentation");
  const auto found = std::ranges::find(snapshot->items, hash, &ui::LibraryItem::hash);
  test::require(found != snapshot->items.end(), "Missing generated hash in presentation");
  return *found;
}
ui::Target target(const QSignalSpy& snapshots, const core::TorrentHash& hash) {
  const auto snapshot = latest(snapshots);
  return {item(snapshot, hashText(hash)).hash, snapshot->revision};
}
core::LibrarySnapshot saved(const test::OwnedEngineFixture& fixture) {
  const auto document = parse(test::read(inventoryPath(fixture)));
  auto result = core::readLibrary(document);
  test::require(result.has_value(), "Cannot read saved generated command result");
  return std::move(*result);
}
const core::SavedDownload& row(const core::LibrarySnapshot& value, const core::TorrentHash& hash) {
  const auto found = std::ranges::find_if(value.downloads, [&](const auto& download) {
    return download.hash && *download.hash == hash;
  });
  test::require(found != value.downloads.end(), "Missing saved generated hash");
  return *found;
}
qint64 completed(const QSignalSpy& telemetry, const QString& hash, qsizetype first = 0) {
  qint64 result = -1;
  for (qsizetype i = first; i < telemetry.size(); ++i) {
    const auto update = qvariant_cast<ui::Telemetry>(telemetry.at(i).at(0));
    if (update.target.hash == hash) { result = std::max(result, update.completed); }
  }
  return result;
}
bool bothInOneDelivery(const QSignalSpy& telemetry, const QString& first, const QString& second) {
  for (qsizetype i = 1; i < telemetry.size(); ++i) {
    const auto a = qvariant_cast<ui::Telemetry>(telemetry.at(i - 1).at(0));
    const auto b = qvariant_cast<ui::Telemetry>(telemetry.at(i).at(0));
    if (a.target.generation == b.target.generation && a.target.generation
        && ((a.target.hash == first && b.target.hash == second) || (a.target.hash == second && b.target.hash == first))
        && a.completed > 0 && b.completed > 0) { return true; }
  }
  return false;
}
struct Stamp { dev_t device{}; ino_t inode{}; QByteArray raw; };
Stamp stamp(const QString& path) {
  struct stat value{}; test::require(::lstat(path.toStdString().c_str(), &value) == 0, "Cannot stat generated command file");
  return {value.st_dev, value.st_ino, test::read(path)};
}
void wire(ui::LibraryWindow& window, app::SessionBridge& bridge) {
  QObject::connect(&bridge, &app::SessionBridge::snapshotReady, &window, &ui::LibraryWindow::setPresentation);
  QObject::connect(&bridge, &app::SessionBridge::busyChanged, &window, &ui::LibraryWindow::setBusy);
  QObject::connect(&bridge, &app::SessionBridge::progressBatchReady, &window, &ui::LibraryWindow::setTelemetryBatch);
  QObject::connect(&window, &ui::LibraryWindow::downloadActionRequested, &bridge, &app::SessionBridge::downloadAction);
  QObject::connect(&window, &ui::LibraryWindow::timedPauseRequested, &bridge, &app::SessionBridge::pauseFor);
  QObject::connect(&window, &ui::LibraryWindow::torrentDiscoveryRequested, &bridge, &app::SessionBridge::setTorrentDiscovery);
}
void menuCases() {
  QTest::addColumn<int>("route");
  QTest::newRow("direct") << 0;
  QTest::newRow("torrent-menu") << 1;
  QTest::newRow("context-menu") << 2;
}

bool clickCommand(ui::LibraryWindow& window, QTableView& table, const QString& hash,
                  const char* name, int route, app::SessionBridge* refreshBoth = nullptr) {
  auto* proxy = qobject_cast<QSortFilterProxyModel*>(table.model());
  auto* action = window.findChild<QAction*>(name);
  if (!proxy || !action) { return false; }
  const auto index = proxy->mapFromSource(window.model().index(window.model().rowFor(hash), 0));
  if (!index.isValid()) { return false; }
  table.setFocus();
  if (refreshBoth) { table.selectAll(); }
  else { table.selectRow(index.row()); }
  table.scrollTo(index);
  QCoreApplication::processEvents();
  QSignalSpy triggered(action, &QAction::triggered);
  auto click = [action, refreshBoth, &table, &window](QMenu* menu) {
    if (!menu || !menu->isVisible()) { return; }
    if (refreshBoth) {
      const auto revision = window.model().revision();
      const auto top = table.model()->index(0, 0).data(ui::LibraryModel::HashRole);
      table.sortByColumn(0, Qt::DescendingOrder);
      if (!refreshBoth->refresh() || !QTest::qWaitFor([&] {
            return !refreshBoth->busy() && window.model().revision() > revision && action->isEnabled();
          }, 2000) || table.selectionModel()->selectedRows().size() != 2 || !menu->isVisible()
          || table.model()->index(1, 0).data(ui::LibraryModel::HashRole) != top) {
        menu->close();
        return;
      }
    }
    const auto rect = menu->actionGeometry(action);
    if (action->isEnabled() && rect.isValid() && menu->rect().contains(rect.center())) {
      QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, rect.center());
    }
    if (menu->isVisible()) { menu->close(); }
  };
  if (route == 1) {
    auto* bar = window.menuBar();
    auto* menu = window.findChild<QMenu*>("classic-torrent-menu");
    if (!menu) { return false; }
    QTest::mouseClick(bar, Qt::LeftButton, Qt::NoModifier, bar->actionGeometry(menu->menuAction()).center());
    QCoreApplication::processEvents();
    click(menu);
  } else {
    const auto point = table.visualRect(index).center();
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &window, [&window] {
      for (auto* menu : window.findChildren<QMenu*>("classic-torrent-context")) { menu->close(); }
    });
    timeout.start(3000);
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &window, [click] {
      click(qobject_cast<QMenu*>(QApplication::activePopupWidget()));
    });
    timer.start(50);
    QContextMenuEvent event(QContextMenuEvent::Mouse, point, table.viewport()->mapToGlobal(point));
    QApplication::sendEvent(table.viewport(), &event);
  }
  return triggered.size() == 1;
}
void configureMenuFixture(test::OwnedEngineFixture& fixture) {
    lt::entry settings(lt::entry::dictionary_type{});
    settings["Bind IP"] = "127.0.0.1";
    settings["Enforce Bind IP"] = 1;
    for (const auto* name : {"TCP.Listen.Port.Enable", "peercontrol.udp.public.enable", "Server Enable UDP",
        "IPV6 Enable Support", "Peer Source Selection Default.DHT", "Peer Source Selection Default.PeerExchange",
        "Plugin.DHT.dht.enabled", "Plugin.mldht.enable", "PluginInfo.mldht.enabled", "Plugin.UPnP.upnp.enable",
        "Plugin.UPnP.natpmp.enable"}) { settings[name] = 0; }
    settings["Tracker Client Enable TCP"] = 1;
    settings["Tracker Client Enable UDP"] = 0;
    settings["Peer Source Selection Default.Tracker"] = 1;
    test::write(fixture.profile + "/biglybt.config", QByteArray::fromStdString(test::encoded(settings)));
}
} // namespace

class LibraryCommandsBridgeTests final : public QObject {
  Q_OBJECT
private slots:

  void activeFileEditPreservesUnselectedConstructorSkip(){
    for(const auto& kind:std::array<std::string,2>{"C","X"}){
      test::OwnedEngineFixture fixture(true);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);for(const auto& file:fixture.files){test::write(fixture.payload+'/'+file.relative,{});}
      auto state=parse(test::read(fixture.stateFile));auto attrs=core::Document::parse(encoded(*state.find("attributes")));QVERIFY(attrs);QVERIFY(attrs->replaceValue("storetypes","l1:"+kind+"1:"+kind+'e'));QVERIFY(state.replaceValue("attributes",attrs->serialize()));test::write(fixture.stateFile,QByteArray::fromStdString(state.serialize()));
      auto inventory=parse(test::read(inventoryPath(fixture)));auto entry=core::Document::parse(encoded(inventory.find("downloads")->children[0]));QVERIFY(entry);QVERIFY(entry->eraseValue("file_priorities"));QVERIFY(entry->replaceValue("state","i70e"));QVERIFY(inventory.replaceValue("downloads","l"+entry->serialize()+'e'));test::write(inventoryPath(fixture),QByteArray::fromStdString(inventory.serialize()));
      const auto sibling=stamp(fixture.payload+'/'+fixture.files[1].relative);
      app::SessionBridge bridge;QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),details(&bridge,&app::SessionBridge::detailsReady),closed(&bridge,&app::SessionBridge::sessionClosed),messages(&bridge,&app::SessionBridge::messageReady);
      QVERIFY(bridge.open(fixture.native(),fixture.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots),30000);auto revision=latest(snapshots)->revision;QVERIFY(bridge.downloadAction({target(snapshots,*fixture.hash)},Action::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);
      revision=latest(snapshots)->revision;QVERIFY(bridge.downloadAction({target(snapshots,*fixture.hash)},Action::Pause));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,10000);
      QVERIFY(bridge.details(target(snapshots,*fixture.hash)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!details.empty(),5000);auto current=qvariant_cast<ui::Details>(details.last().at(0));QVERIFY(current.files&&current.files->items.size()==2);QVERIFY(current.files->items[0].skipped&&current.files->items[1].skipped);details.clear();
      revision=latest(snapshots)->revision;QVERIFY(bridge.filePolicy(target(snapshots,*fixture.hash),{0},1,false));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);
      QVERIFY2(bridge.details(target(snapshots,*fixture.hash)),"Cannot request edited details");QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!details.empty(),5000);current=qvariant_cast<ui::Details>(details.last().at(0));QVERIFY(current.files&&current.files->items.size()==2);QVERIFY2(!current.files->items[0].skipped,messages.empty()?"Selected file stayed skipped":qPrintable(messages.last().at(0).toString()));QCOMPARE(current.files->items[0].priority,1);QVERIFY(current.files->items[1].skipped);QCOMPARE(current.files->items[1].priority,0);
      const auto after=stamp(fixture.payload+'/'+fixture.files[1].relative);QCOMPARE(after.device,sibling.device);QCOMPARE(after.inode,sibling.inode);QCOMPARE(after.raw,sibling.raw);
      QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.first().at(1).toBool()&&closed.first().at(2).toBool());const auto savedInventory=parse(test::read(inventoryPath(fixture)));const auto policy=compat::originalFilePolicy(savedInventory.find("downloads")->children[0],2);QVERIFY(policy);QVERIFY(!(*policy)[0].skipped&&(*policy)[0].priority==1&&(*policy)[1].skipped&&(*policy)[1].priority==0);
    }
  }
  void activeCompactDetailsUseCurrentOwnerInsteadOfStoppedDefaults() {
    QStringList mismatches;
    for(const auto& kind:std::array<std::string,2>{"C","X"}){
      test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);const auto path=fixture.payload+'/'+fixture.files.front().relative;test::write(path,QByteArray());auto state=parse(test::read(fixture.stateFile));auto attrs=core::Document::parse(encoded(*state.find("attributes")));QVERIFY(attrs);QVERIFY(attrs->replaceValue("storetypes","l1:"+kind+'e'));QVERIFY(state.replaceValue("attributes",attrs->serialize()));test::write(fixture.stateFile,QByteArray::fromStdString(state.serialize()));auto inventory=parse(test::read(inventoryPath(fixture)));auto entry=core::Document::parse(encoded(inventory.find("downloads")->children[0]));QVERIFY(entry);QVERIFY(entry->eraseValue("file_priorities"));QVERIFY(entry->replaceValue("state","i70e"));QVERIFY(inventory.replaceValue("downloads","l"+entry->serialize()+'e'));test::write(inventoryPath(fixture),QByteArray::fromStdString(inventory.serialize()));
      app::SessionBridge bridge;QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),details(&bridge,&app::SessionBridge::detailsReady),closed(&bridge,&app::SessionBridge::sessionClosed);
      QVERIFY(bridge.open(fixture.native(),fixture.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots),30000);QVERIFY(bridge.details(target(snapshots,*fixture.hash)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!details.isEmpty(),5000);auto stopped=qvariant_cast<ui::Details>(details.last().at(0));QVERIFY(stopped.files&&stopped.files->items.size()==1);QVERIFY(!stopped.files->items[0].skipped);details.clear();const auto revision=latest(snapshots)->revision;QVERIFY(bridge.downloadAction({target(snapshots,*fixture.hash)},Action::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);QVERIFY(bridge.details(target(snapshots,*fixture.hash)));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!details.isEmpty(),5000);auto active=qvariant_cast<ui::Details>(details.last().at(0));QVERIFY(active.files&&active.files->items.size()==1);if(!active.files->items[0].skipped){mismatches.append(QString::fromStdString(kind));}
      QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.first().at(1).toBool()&&closed.first().at(2).toBool());auto lease=storage::ProfileLease::acquire(fixture.native());QVERIFY(lease);
    }
    QVERIFY2(mismatches.empty(),qPrintable(QStringLiteral("Active constructor Skip lost in Files: ")+mismatches.join(',')));
  }

  void compactSkipUnskipAllocatesAndDownloadsThroughNormalHost() {
    for(const auto& kind:std::array<std::string,2>{"C","X"}){
      test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);const auto path=fixture.payload+'/'+fixture.files.front().relative;
      if(kind=="C"){test::write(path,QByteArray());}
      auto source=parse(test::read(fixture.stateFile));auto attrs=core::Document::parse(encoded(*source.find("attributes")));QVERIFY(attrs);QVERIFY(attrs->replaceValue("storetypes","l1:"+kind+'e'));QVERIFY(source.replaceValue("attributes",attrs->serialize()));test::write(fixture.stateFile,QByteArray::fromStdString(source.serialize()));editRow(fixture,0,{{"state","i70e"},{"allocated","i1e"}});
      app::SessionBridge bridge;QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),telemetry(&bridge,&app::SessionBridge::progressReady),closed(&bridge,&app::SessionBridge::sessionClosed),messages(&bridge,&app::SessionBridge::messageReady);
      QVERIFY(bridge.open(fixture.native(),fixture.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots),30000);
      auto revision=latest(snapshots)->revision;QVERIFY(bridge.filePolicy(target(snapshots,*fixture.hash),{0},0,true));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);QVERIFY2(!QFileInfo::exists(path),messages.isEmpty()?"Skip did not remove unneeded compact data":messages.last().at(0).toString().toUtf8().constData());
      revision=latest(snapshots)->revision;QVERIFY(bridge.filePolicy(target(snapshots,*fixture.hash),{0},0,false));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);QVERIFY2(QFileInfo::exists(path),messages.isEmpty()?"Unskip did not allocate its own missing leaf":messages.last().at(0).toString().toUtf8().constData());QCOMPARE(QFileInfo(path).size(),qint64(0));
      const auto selected=parse(test::read(fixture.stateFile));QCOMPARE(selected.find("attributes")->find("storetypes")->children[0].bytes,kind=="C"?std::string_view("L"):std::string_view("R"));
      revision=latest(snapshots)->revision;QVERIFY(bridge.downloadAction({target(snapshots,*fixture.hash)},Action::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);QTRY_VERIFY_WITH_TIMEOUT(completed(telemetry,hashText(*fixture.hash))==test::OwnedEngineFixture::PayloadBytes,45000);if(kind=="C"){QCOMPARE(test::read(path),fixture.files.front().expected);}
      QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.first().at(1).toBool()&&closed.first().at(2).toBool());if(kind=="C"){QCOMPARE(test::read(path),fixture.files.front().expected);}else{QFile data(path);QVERIFY(data.open(QIODevice::ReadOnly));const auto control=fixture.profile+QStringLiteral("/active/")+hashText(*fixture.hash)+QStringLiteral("/fmfile0.dat.2");auto io=storage::OriginalFileIo::open(data.handle(),{0,131072,16384},storage::OriginalStorageKind::Reordered,test::read(control).toStdString());QVERIFY2(io,io?"":io.error().message.c_str());std::vector<std::byte> buffer(131072);auto count=io->read(0,buffer);QVERIFY(count);QVERIFY(count->complete());QCOMPARE(count->physicalBytes,std::uint64_t(buffer.size()));QCOMPARE(QByteArray(reinterpret_cast<const char*>(buffer.data()),buffer.size()),fixture.files.front().expected);}auto lease=storage::ProfileLease::acquire(fixture.native());QVERIFY(lease);const auto finished=parse(test::read(fixture.stateFile));QVERIFY(!finished.find("attributes")->find("BiglyBTC.selectionAbsent"));QVERIFY(QFile::remove(path));const std::array<std::uint8_t,1> mask{1};auto missing=storage::setFilePolicies(*lease,*fixture.hash,std::vector<compat::FilePolicy>{{false,0}},storage::FileSelectionIntent{mask,false});QVERIFY(!missing);QCOMPARE(missing.error().code,storage::ErrorCode::Missing);QVERIFY(!QFileInfo::exists(path));
    }
  }

  void explicitUnskipMaskReachesStoppedProfileOwner() {
    for(const auto& variant:std::array<std::string,3>{"C","X","packed-C"}){
      const bool packed=variant=="packed-C";const std::string kind=packed?"C":variant;
      test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);
      auto state=parse(test::read(fixture.stateFile));auto info=core::Document::parse(encoded(*state.find("info")));QVERIFY(info);
      const auto payloadPath=fixture.payload+'/'+fixture.files.front().relative;const auto payloadBefore=packed?test::read(payloadPath).first(50000):test::read(payloadPath);
      QByteArray hashes;const qsizetype piece=packed?16384:262144;for(qsizetype at=0;at<payloadBefore.size();at+=piece){hashes+=QCryptographicHash::hash(payloadBefore.mid(at,piece),QCryptographicHash::Sha1);}
      QVERIFY(info->replaceValue("piece length","i"+std::to_string(piece)+'e'));QVERIFY(info->replaceValue("pieces",std::to_string(hashes.size())+':'+hashes.toStdString()));
      if(packed){QVERIFY(info->replaceValue("length","i50000e"));test::write(payloadPath,payloadBefore.last(848));}
      const auto infoHash=QCryptographicHash::hash(QByteArray::fromStdString(info->serialize()),QCryptographicHash::Sha1);
      auto hash=core::TorrentHash::parse(std::string_view(infoHash.constData(),static_cast<std::size_t>(infoHash.size())));QVERIFY(hash);
      QVERIFY(state.replaceValue("info",info->serialize()));auto attrs=core::Document::parse(encoded(*state.find("attributes")));QVERIFY(attrs);QVERIFY(attrs->replaceValue("storetypes","l1:"+kind+'e'));QVERIFY(state.replaceValue("attributes",attrs->serialize()));
      const auto oldState=fixture.stateFile;fixture.hash=*hash;fixture.stateFile=fixture.profile+QStringLiteral("/active/")+hashText(*hash)+QStringLiteral(".dat");
      test::write(fixture.stateFile,QByteArray::fromStdString(state.serialize()));QVERIFY(QFile::remove(oldState));
      editRow(fixture,0,{{"torrent_hash",std::to_string(infoHash.size())+':'+infoHash.toStdString()},{"torrent",bytes(fixture.stateFile)},{"state","i70e"},{"file_priorities","li-1ee"}});
      if(packed){test::write(fixture.profile+QStringLiteral("/active/")+hashText(*hash)+QStringLiteral("/fmfile0.dat"),QByteArray("d6:lengthi50000e7:versioni0ee"));}
      app::SessionBridge bridge;QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed),messages(&bridge,&app::SessionBridge::messageReady);
      QVERIFY(bridge.open(fixture.native(),fixture.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots),30000);
      const auto revision=latest(snapshots)->revision;QVERIFY(bridge.filePolicy(target(snapshots,*hash),{0},0,false));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);
      const auto actual=parse(test::read(fixture.stateFile));const auto* stores=actual.find("attributes")->find("storetypes");QVERIFY(stores);
      QVERIFY2(stores->children[0].bytes==(kind=="C"?"L":"R"),messages.isEmpty()?"No message":messages.last().at(0).toString().toUtf8().constData());
      QCOMPARE(test::read(payloadPath),payloadBefore);QCOMPARE(row(saved(fixture),*hash).startup,core::StartupState::Stopped);
      QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.first().at(1).toBool()&&closed.first().at(2).toBool());
    }
  }

  void importsOriginalLinearBackupWithoutChangingPayloadAtStartOrClose() {
    test::OwnedEngineFixture fixture(false);QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(),30000);
    const auto payload=fixture.payload+'/'+fixture.files.front().relative;const auto expected=fixture.files.front().expected;test::write(payload,expected);
    const auto backup=fixture.profile+QStringLiteral("/active/")+hashText(*fixture.hash)+QStringLiteral("/fmfile0.dat.bak");test::write(backup,QByteArray("d6:lengthi131072e7:versioni0ee"));editRow(fixture,0,{{"state","i70e"},{"allocated","i1e"}});
    app::SessionBridge bridge;QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(),fixture.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots),30000);QVERIFY(QFileInfo::exists(backup));const auto revision=latest(snapshots)->revision;
    QVERIFY(bridge.downloadAction({target(snapshots,*fixture.hash)},Action::Start));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo::exists(backup),15000);QCOMPARE(test::read(payload),expected);
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);QVERIFY(closed.first().at(1).toBool()&&closed.first().at(2).toBool());QCOMPARE(test::read(payload),expected);auto lease=storage::ProfileLease::acquire(fixture.native());QVERIFY(lease);
  }

  void initTestCase() {
    const auto expected = qEnvironmentVariableIsSet("BIGLYBTC_TEST_XVFB")
        ? QStringLiteral("xcb") : QStringLiteral("offscreen");
    QCOMPARE(QGuiApplication::platformName(), expected);
    QApplication::setQuitOnLastWindowClosed(false);
  }

  void rejectsWholeSelectionBeforeFirstSavedOrEngineMutation_data() {
    QTest::addColumn<int>("invalid");
    QTest::newRow("stale-second") << 0;
    QTest::newRow("unknown-second") << 1;
    QTest::newRow("duplicate-second") << 2;
    QTest::newRow("unauthorized-second") << 3;
    QTest::newRow("invalid-action-next") << 4;
    QTest::newRow("invalid-action-large") << 5;
  }
  void rejectsWholeSelectionBeforeFirstSavedOrEngineMutation() {
    QFETCH(int, invalid);
    test::OwnedEngineFixture single(false), multi(true);
    appendMultifile(single, multi);
    editRow(single, 0, {{"state", "i75e"}});
    if (invalid != 3) { editRow(single, 1, {{"state", "i75e"}}); }
    else { editRow(single, 1, {{"errorType", "i1e"}}); }
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QSignalSpy telemetry(&bridge, &app::SessionBridge::progressReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(single.native(), single.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    // The preview open validates before optional engine creation. Explicit
    // refresh obtains permissions from the actual qualified managed owner.
    const auto opened = latest(snapshots)->revision;
    QVERIFY(bridge.refresh());
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > opened, 5000);
    const auto before = latest(snapshots);
    QVERIFY(item(before, hashText(*single.hash)).actionMask & ui::downloadActionBit(Action::Pause));
    const auto inventory = stamp(inventoryPath(single));
    const auto firstState = stamp(single.stateFile);
    const auto secondPath = single.profile + QStringLiteral("/active/") + hashText(*multi.hash) + QStringLiteral(".dat");
    const auto secondState = stamp(secondPath);
    ui::DownloadTargets selection{target(snapshots, *single.hash), target(snapshots, *multi.hash)};
    Action action = Action::Pause;
    if (invalid == 0) { --selection.back().generation; }
    if (invalid == 1) { selection.back().hash = QString(40, QLatin1Char('F')); }
    if (invalid == 2) { selection.back() = selection.front(); }
    if (invalid == 3) { QVERIFY(!(item(before, hashText(*multi.hash)).actionMask & ui::downloadActionBit(Action::Pause))); }
    if (invalid == 4) { action = static_cast<Action>(10); }
    if (invalid == 5) { action = static_cast<Action>(999); }
    const auto messageCount = messages.count();
    QVERIFY(bridge.downloadAction(selection, action));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > before->revision
        && messages.count() > messageCount, 5000);
    const auto after = stamp(inventoryPath(single));
    QCOMPARE(after.device, inventory.device); QCOMPARE(after.inode, inventory.inode); QCOMPARE(after.raw, inventory.raw);
    const auto firstAfter = stamp(single.stateFile); const auto secondAfter = stamp(secondPath);
    QCOMPARE(firstAfter.device, firstState.device); QCOMPARE(firstAfter.inode, firstState.inode); QCOMPARE(firstAfter.raw, firstState.raw);
    QCOMPARE(secondAfter.device, secondState.device); QCOMPARE(secondAfter.inode, secondState.inode); QCOMPARE(secondAfter.raw, secondState.raw);
    QCOMPARE(telemetry.count(), 0);
    for (const auto& file : single.files) {
      QCOMPARE(test::read(single.payload + '/' + file.relative), QByteArray(file.expected.size(), '\0'));
    }
    QVERIFY(!QFileInfo::exists(inventoryPath(single) + QStringLiteral(".saving")));
    QVERIFY(messages.last().at(0).toString() != QStringLiteral("Download command applied"));
    QVERIFY(bridge.closeSession()); QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 15000);
    QVERIFY(closed.first().at(1).toBool()); QVERIFY(closed.first().at(2).toBool());
    auto released = storage::ProfileLease::acquire(single.native()); QVERIFY(released);
  }

  void activeFileSelectionRetiresAndReadmitsWithoutChangingManualIntent() {
    test::OwnedEngineFixture single(false, true), multi(true, true);
    appendMultifile(single,multi);MixedPartialPeer peer(single,multi);
    auto state=parse(test::read(single.stateFile));auto attrs=core::Document::parse(encoded(*state.find("attributes")));
    QVERIFY(attrs);QVERIFY(attrs->replaceValue("dnd_sf","3:dnd"));
    QVERIFY(attrs->replaceValue("dnd_pfx","5:skip_"));QVERIFY(attrs->replaceValue("incompfilesuffix","5:.part"));
    QVERIFY(state.replaceValue("attributes",attrs->serialize()));test::write(single.stateFile,QByteArray::fromStdString(state.serialize()));
    QTRY_VERIFY_WITH_TIMEOUT(peer.ready(),30000);
    ui::LibraryWindow window;app::SessionBridge bridge;wire(window,bridge);
    QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),telemetry(&bridge,&app::SessionBridge::progressReady);
    QSignalSpy closed(&bridge,&app::SessionBridge::sessionClosed),details(&bridge,&app::SessionBridge::detailsReady);
    QVERIFY(bridge.open(single.native(),peer.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots),30000);
    auto revision=latest(snapshots)->revision;QVERIFY(bridge.refresh());
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,5000);
    revision=latest(snapshots)->revision;
    QVERIFY(bridge.downloadAction({target(snapshots,*single.hash),target(snapshots,*multi.hash)},Action::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,10000);
    const auto first=hashText(*single.hash),second=hashText(*multi.hash);
    QTRY_VERIFY_WITH_TIMEOUT(completed(telemetry,first)>0&&completed(telemetry,second)>0,30000);
    QVERIFY(bridge.details(target(snapshots,*single.hash)));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&!details.isEmpty(),5000);
    const auto shown=qvariant_cast<ui::Details>(details.last().at(0));QVERIFY(shown.files&&shown.files->canEdit);
    revision=latest(snapshots)->revision;const auto prior=target(snapshots,*single.hash);
    QVERIFY(bridge.filePolicy(prior,{0},0,false));QVERIFY(bridge.busy());QVERIFY(!bridge.filePolicy(prior,{0},0,true));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);
    auto intent=saved(single);QVERIFY(row(intent,*single.hash).downloaded&&*row(intent,*single.hash).downloaded>0);
    QCOMPARE(row(intent,*single.hash).startup,core::StartupState::Waiting);
    QVERIFY(item(latest(snapshots),second).state!=QStringLiteral("Stopped"));
    auto document=parse(test::read(inventoryPath(single)));auto policy=compat::originalFilePolicy(document.find("downloads")->children[0],1);
    QVERIFY(policy&&!policy->front().skipped&&policy->front().priority==0);
    const auto before=test::read(inventoryPath(single));revision=latest(snapshots)->revision;
    QVERIFY(bridge.filePolicy(prior,{0},0,true));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,5000);
    QCOMPARE(test::read(inventoryPath(single)),before); // Prior target cannot retire the replacement admission.
    revision=latest(snapshots)->revision;QVERIFY(bridge.downloadAction({target(snapshots,*single.hash)},Action::Pause));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,5000);
    QTRY_COMPARE_WITH_TIMEOUT(item(latest(snapshots),first).state,QStringLiteral("Paused"),5000);
    revision=latest(snapshots)->revision;QVERIFY(bridge.filePolicy(target(snapshots,*single.hash),{0},0,true));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots)->revision>revision,15000);
    QTRY_COMPARE_WITH_TIMEOUT(item(latest(snapshots),first).state,QStringLiteral("Paused"),10000);
    intent=saved(single);QVERIFY(std::ranges::any_of(intent.paused,[&](const auto& value){return value.hash==*single.hash;}));
    QCOMPARE(row(intent,*single.hash).startup,core::StartupState::Stopped);
    const auto old=single.payload+'/'+single.files.front().relative;
    const auto moved=QFileInfo(old).absolutePath()+QStringLiteral("/dnd/skip_")+QFileInfo(old).fileName()+QStringLiteral(".part");
    QVERIFY(!QFileInfo::exists(old));QVERIFY(QFileInfo::exists(moved));
    auto afterState=parse(test::read(single.stateFile));const auto* links=afterState.find("attributes")->find("filelinks2");
    QVERIFY(links&&links->children.size()==1&&links->children[0].bytes.ends_with(moved.toStdString()));
    QVERIFY(item(latest(snapshots),second).state!=QStringLiteral("Stopped"));
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.count(),1,15000);
    QVERIFY(closed.first().at(1).toBool());QVERIFY(closed.first().at(2).toBool());
    auto lease=storage::ProfileLease::acquire(single.native());QVERIFY(lease);
  }

  void mixedTargetsRouteSavedIntentAndActualProgressIndependently_data() { menuCases(); }
  void mixedTargetsRouteSavedIntentAndActualProgressIndependently() {
    QFETCH(int, route);
    test::OwnedEngineFixture single(false, true), multi(true, true);
    QVERIFY(*single.hash != *multi.hash);
    appendMultifile(single, multi); MixedPartialPeer peer(single, multi, true);
    QTRY_VERIFY_WITH_TIMEOUT(peer.ready(), 30000);
    ui::LibraryWindow window; app::SessionBridge bridge; wire(window, bridge);
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy telemetry(&bridge, &app::SessionBridge::progressReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    window.show();
    QVERIFY(bridge.open(single.native(), peer.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto opened = latest(snapshots)->revision;
    QVERIFY(bridge.refresh()); QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > opened, 5000);
    auto previous = latest(snapshots)->revision;
    QVERIFY(bridge.downloadAction({target(snapshots, *single.hash), target(snapshots, *multi.hash)}, Action::Start));
    QVERIFY(bridge.busy()); QVERIFY(!bridge.refresh());
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > previous, 10000);
    auto intent = saved(single);
    QCOMPARE(row(intent, *single.hash).startup, core::StartupState::Waiting);
    QCOMPARE(row(intent, *multi.hash).startup, core::StartupState::Waiting);
    QCOMPARE(intent.paused.size(), std::size_t{0});
    const auto firstHash = hashText(*single.hash), secondHash = hashText(*multi.hash);
    QTRY_VERIFY_WITH_TIMEOUT(bothInOneDelivery(telemetry, firstHash, secondHash), 30000);
    QVERIFY(completed(telemetry, firstHash) > 0); QVERIFY(completed(telemetry, secondHash) > 0);
    QVERIFY(completed(telemetry, firstHash) < test::OwnedEngineFixture::PayloadBytes);
    QVERIFY(completed(telemetry, secondHash) < test::OwnedEngineFixture::PayloadBytes);
    QVERIFY(window.model().rowFor(firstHash) >= 0 && window.model().rowFor(secondHash) >= 0);
    previous = latest(snapshots)->revision;
    if (route == 0) { QVERIFY(bridge.downloadAction({target(snapshots, *single.hash)}, Action::Pause)); }
    else { QVERIFY(clickCommand(window, window.incompleteTable(), firstHash, "classic-pause", route)); }
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > previous, 5000);
    intent = saved(single);
    QCOMPARE(intent.paused.size(), std::size_t{1}); QCOMPARE(intent.paused.front().hash, *single.hash);
    QCOMPARE(row(intent, *single.hash).startup, core::StartupState::Stopped);
    QCOMPARE(row(intent, *multi.hash).startup, core::StartupState::Waiting);
    QTRY_VERIFY_WITH_TIMEOUT(item(latest(snapshots), firstHash).state == QStringLiteral("Paused"), 5000);
    // Ignore any progress delivered while the menu was open or Pause was pending.
    const auto snapshotBytes = item(latest(snapshots), secondHash).completed;
    QVERIFY(snapshotBytes.has_value());
    const auto atPause = std::max(*snapshotBytes, completed(telemetry, secondHash));
    const auto pauseTelemetry = telemetry.size();
    constexpr auto available = test::OwnedEngineFixture::PayloadBytes - MixedPartialPeer::PieceBytes;
    QVERIFY(atPause < available);
    peer.releasePenultimate();
    QTRY_VERIFY_WITH_TIMEOUT(completed(telemetry, secondHash, pauseTelemetry) >= available, 20000);
    QVERIFY(item(latest(snapshots), secondHash).state != QStringLiteral("Stopped"));
    QCOMPARE(MixedPartialPeer::penultimate(single, single, true), QByteArray(MixedPartialPeer::PieceBytes, '\0'));
    previous = latest(snapshots)->revision;
    if (route == 0) { QVERIFY(bridge.downloadAction({target(snapshots, *single.hash)}, Action::Resume)); }
    else { QVERIFY(clickCommand(window, window.incompleteTable(), firstHash, "classic-resume", route)); }
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > previous, 5000);
    intent = saved(single); QVERIFY(intent.paused.empty());
    QCOMPARE(row(intent, *single.hash).startup, core::StartupState::Queued);
    // Stop one hash while the other real handle remains admitted. Completion
    // cannot win this race: BOTH owned peers lack their final piece.
    previous = latest(snapshots)->revision;
    QVERIFY(bridge.downloadAction({target(snapshots, *single.hash)}, Action::Stop));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > previous, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(item(latest(snapshots), firstHash).state == QStringLiteral("Stopped"), 10000);
    QVERIFY(item(latest(snapshots), secondHash).state != QStringLiteral("Stopped"));
    intent = saved(single);
    QCOMPARE(row(intent, *single.hash).startup, core::StartupState::Stopped);
    QCOMPARE(row(intent, *multi.hash).startup, core::StartupState::Waiting);
    QVERIFY(row(intent, *single.hash).downloaded && *row(intent, *single.hash).downloaded > 0);
    previous = latest(snapshots)->revision;
    QVERIFY(bridge.downloadAction({target(snapshots, *multi.hash)}, Action::Stop));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > previous, 5000);
    QTRY_VERIFY_WITH_TIMEOUT(item(latest(snapshots), secondHash).state == QStringLiteral("Stopped"), 10000);
    intent = saved(single);
    QVERIFY(row(intent, *multi.hash).downloaded && *row(intent, *multi.hash).downloaded > 0);
    QCOMPARE(row(intent, *single.hash).position, std::optional<std::int64_t>{1});
    QCOMPARE(row(intent, *multi.hash).position, std::optional<std::int64_t>{2});
    QVERIFY(bridge.closeSession()); QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 15000);
    QVERIFY(closed.first().at(1).toBool()); QVERIFY(closed.first().at(2).toBool());
    QVERIFY(single.accountingIntact(false));
    auto released = storage::ProfileLease::acquire(single.native()); QVERIFY(released);
  }

  void unsupportedDiscoveryIsPreserved_data() {
    QTest::addColumn<bool>("networks");
    QTest::addColumn<QByteArray>("announce");
    QTest::newRow("implicit-networks") << true << QByteArray{};
    QTest::newRow("decentralized") << false << QByteArray("6:dht://");
    const QByteArray overlay("http://actual.i2p/announce");
    QTest::newRow("overlay-only") << false << (QByteArray::number(overlay.size()) + ':' + overlay);
    QTest::newRow("cached-primary-only") << true << QByteArray("cache-primary");
    QTest::newRow("cached-tiers") << true << QByteArray("cache");
    QTest::newRow("inventory-backup") << true << QByteArray(".bak");
    QTest::newRow("inventory-saving") << true << QByteArray(".saving");
    QTest::newRow("wrong-metadata") << true << QByteArray("wrong");
    QTest::newRow("inactive-tier") << false << QByteArray("tier");
    QTest::newRow("duplicate-sources") << false << QByteArray("duplicate");
    QTest::newRow("trackerless") << false << QByteArray{};
    QTest::newRow("empty-announce") << false << QByteArray("0:");
  }
  void unsupportedDiscoveryIsPreserved() {
    QFETCH(bool, networks);
    QFETCH(QByteArray, announce);
    test::OwnedEngineFixture fixture(false);
    editRow(fixture, 0, {{"state", "i70e"}});
    auto state = parse(test::read(fixture.stateFile));
    const auto backup = fixture.stateFile + ".bak";
    const auto original = test::read(fixture.stateFile);
    if (announce == "wrong") {
      test::write(backup, original);
      auto info = core::Document::parse(encoded(*state.find("info")));
      QVERIFY(info && info->replaceValue("name", "9:other.bin"));
      QVERIFY(state.replaceValue("info", info->serialize()));
    } else if (networks && announce.isEmpty()) {
      auto attrs = core::Document::parse(encoded(*state.find("attributes")));
      QVERIFY(attrs && attrs->eraseValue("networks"));
      QVERIFY(state.replaceValue("attributes", attrs->serialize()));
    } else if (announce == "tier" || announce == "duplicate") {
      const std::string url = "http://127.0.0.1:1/announce";
      QVERIFY(state.replaceValue("announce", std::to_string(url.size()) + ":" + url));
      if (announce == "tier") {
        const std::string udp = "udp://127.0.0.1:1/announce";
        QVERIFY(state.replaceValue("announce-list", "ll" + std::to_string(udp.size()) + ":" + udp + "ee"));
      } else {
        auto attrs = core::Document::parse(encoded(*state.find("attributes")));
        QVERIFY(attrs && attrs->replaceValue("peersources", "l8:Incoming8:Incominge"));
        QVERIFY(state.replaceValue("attributes", attrs->serialize()));
      }
    } else if (!networks && !announce.isEmpty()) {
      QVERIFY(state.replaceValue("announce", announce.toStdString()));
    }
    test::write(fixture.stateFile, QByteArray::fromStdString(state.serialize()));
    configureMenuFixture(fixture);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.native()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto before = test::read(fixture.stateFile);
    const auto cache = fixture.profile + "/active/cache.dat";
    if (announce.startsWith("cache")) {
      const auto hash = fixture.hash->bytes();
      const auto key = std::string(reinterpret_cast<const char*>(hash.data()), hash.size());
      const std::string url = "http://127.0.0.1:1/cached";
      const auto tracker = std::to_string(url.size()) + ":" + url;
      const auto tiers = announce == "cache" ? "2:agll" + tracker + "ee" : std::string{};
      const auto data = "d5:stateld" + tiers + "2:au" + tracker + "4:hash20:" + key + "eee";
      auto file = gzopen(cache.toUtf8().constData(), "wb");
      QVERIFY(file);
      const auto written = gzwrite(file, data.data(), static_cast<unsigned>(data.size()));
      QCOMPARE(gzclose(file), Z_OK);
      QCOMPARE(written, int(data.size()));
    }
    const auto cacheBefore = QFile::exists(cache) ? test::read(cache) : QByteArray{};
    const auto config = inventoryPath(fixture);
    const auto initial = test::read(config);
    if (announce.startsWith('.')) {
      test::write(config + QString::fromLatin1(announce), initial);
      test::write(config, "damaged");
    }
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QVERIFY(bridge.setTorrentDiscovery(target(snapshots, *fixture.hash), networks,
                                      networks ? QStringList{"Public"} : QStringList{"Tracker"}));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !messages.empty(), 10000);
    QCOMPARE(test::read(fixture.stateFile), before);
    if (announce == "wrong") { QCOMPARE(test::read(backup), original); }
    if (announce.startsWith("cache")) {
      QCOMPARE(test::read(cache), cacheBefore);
      QVERIFY(bridge.closeSession());
      QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
      auto lease = storage::ProfileLease::acquire(fixture.native());
      QVERIFY(lease);
      QVERIFY(!storage::saveOriginalTorrentOptions(*lease, *fixture.hash, false, {0,4}, {12,4}));
      QCOMPARE(test::read(cache), cacheBefore);
      QCOMPARE(test::read(fixture.stateFile), before);
      return;
    }
    if (announce.startsWith('.')) {
      QCOMPARE(QFile::exists(cache) ? test::read(cache) : QByteArray{}, cacheBefore);
      QCOMPARE(test::read(config), QByteArray("damaged"));
      test::write(config, initial);
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
  }

  void stoppedTorrentDiscoveryPreservesOtherAttributes() {
    test::OwnedEngineFixture fixture(false);
    editRow(fixture, 0, {{"state", "i70e"}});
    auto state = parse(test::read(fixture.stateFile));
    const std::string url = "http://127.0.0.1:1/announce";
    QVERIFY(state.replaceValue("announce", std::to_string(url.size()) + ":" + url));
    auto attributes = core::Document::parse(encoded(*state.find("attributes")));
    QVERIFY(attributes && attributes->replaceValue("peersources", "l3:DHT8:Incominge"));
    QVERIFY(state.replaceValue("attributes", attributes->serialize()));
    test::write(fixture.stateFile, QByteArray::fromStdString(state.serialize()));
    configureMenuFixture(fixture);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.native()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto before = parse(test::read(fixture.stateFile));
    const auto change = [&](bool networks, QStringList selection) {
      const auto current = target(snapshots, *fixture.hash);
      QVERIFY(bridge.setTorrentDiscovery(current, networks, selection));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > current.generation, 10000);
    };
    change(false, {"Tracker"});
    change(true, {"Public", "I2P"});
    const auto after = parse(test::read(fixture.stateFile));
    QCOMPARE(encoded(*after.find("info")), encoded(*before.find("info")));
    const auto* attrs = after.find("attributes");
    QVERIFY(attrs && attrs->find("networks") && attrs->find("peersources"));
    QCOMPARE(encoded(*attrs->find("peersources")), std::string("l7:Tracker8:Incominge"));
    QCOMPARE(encoded(*attrs->find("networks")), std::string("l6:Public3:I2Pe"));
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
  }

  void failedRecheckKeepsTimedPause() {
    test::OwnedEngineFixture fixture(false);
    editRow(fixture, 0, {{"state", "i70e"}});
    configureMenuFixture(fixture);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy sessions(&bridge, &app::SessionBridge::columnLayoutSessionReady);
    QSignalSpy checked(&bridge, &app::SessionBridge::recheckReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.openNormal(fixture.native()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !sessions.empty() && latest(snapshots), 30000);
    QVERIFY(bridge.pauseFor({target(snapshots, *fixture.hash)}, 3));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !saved(fixture).paused.empty(), 5000);
    const auto paused = target(snapshots, *fixture.hash);
    const ui::RecheckKey key{sessions.last()[0].toULongLong(), 1, paused.generation};
    auto state = parse(test::read(fixture.stateFile));
    auto attrs = core::Document::parse(encoded(*state.find("attributes")));
    QVERIFY(attrs && attrs->replaceValue("storetypes", "l1:Xe"));
    QVERIFY(state.replaceValue("attributes", attrs->serialize()));
    test::write(fixture.stateFile, QByteArray::fromStdString(state.serialize()));
    QVERIFY(bridge.forceRecheck({key, {paused}, std::make_shared<std::stop_source>()}));
    const auto terminal = [&] { return checked.empty() ? ui::RecheckPresentation{}
        : qvariant_cast<ui::RecheckPresentation>(checked.last()[0]); };
    QTRY_VERIFY_WITH_TIMEOUT(terminal() && terminal()->terminal, 15000);
    QVERIFY2(terminal()->message.contains("Timed resume cancelled"), qPrintable(terminal()->message));
    QTest::qWait(4000);
    QCOMPARE(saved(fixture).paused.size(), 1u);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
  }

  void timedResumePreservesReplacementPause_data() {
    QTest::addColumn<int>("replacement");
    QTest::newRow("changed-owner") << 0;
    QTest::newRow("missing-owner") << 1;
    QTest::newRow("legacy") << 2;
    QTest::newRow("saved-error") << 3;
  }
  void timedResumePreservesReplacementPause() {
    QFETCH(int, replacement);
    test::OwnedEngineFixture fixture(false);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    QVERIFY(bridge.pauseFor({target(snapshots, *fixture.hash)}, 2));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && saved(fixture).paused.size() == 1, 5000);
    auto inventory = parse(test::read(inventoryPath(fixture)));
    auto pause = core::Document::parse(encoded(inventory.find("pause_data")->children.front()));
    QVERIFY(pause);
    if (replacement == 3) {
      editRow(fixture, 0, {{"errorType", "i1e"}});
    } else {
      if (replacement == 0) { QVERIFY(pause->replaceValue("owner", "i29e")); }
      if (replacement == 1) { QVERIFY(pause->eraseValue("owner")); }
      const auto entry = replacement == 2 ? encoded(*pause->find("hash")) : pause->serialize();
      QVERIFY(inventory.replaceValue("pause_data", "l" + entry + "e"));
      test::write(inventoryPath(fixture), QByteArray::fromStdString(inventory.serialize()));
    }
    QTest::qWait(4000);
    const auto after = saved(fixture);
    QCOMPARE(after.paused.size(), 1u);
    if (replacement == 0) { QCOMPARE(after.paused.front().owner, 29); }
    if (replacement == 3) { QVERIFY(row(after, *fixture.hash).restoredError); }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
  }

  void timedPauseRejectsPendingVerification() {
    test::OwnedEngineFixture fixture(false);
    editRow(fixture, 0, {{"state", "i70e"}, {"BiglyBTC.verifiedSeeding", "i1e"}});
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QVERIFY(bridge.pauseFor({target(snapshots, *fixture.hash)}, 1));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !messages.empty(), 5000);
    QVERIFY(saved(fixture).paused.empty());
    QCOMPARE(row(saved(fixture), *fixture.hash).startup, core::StartupState::Stopped);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
  }

  void timedPauseCannotReleaseImportHold() {
    test::OwnedEngineFixture fixture(false);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto key = hashText(*fixture.hash);
    QVERIFY(bridge.pauseFor({target(snapshots, *fixture.hash)}, 2));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && item(latest(snapshots), key).state == QStringLiteral("Paused"), 5000);
    const auto hold = fixture.profile + "/BiglyBTC.rpc-intake." + key + ".config";
    const auto bytes = QByteArray("d4:hash40:") + key.toLatin1() + "e";
    test::write(hold, bytes);
    QTest::qWait(3500);
    QCOMPARE(test::read(hold), bytes);
    QCOMPARE(saved(fixture).paused.size(), 1u);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
  }

  void timedPauseRespectsNewManualIntent() {
    test::OwnedEngineFixture fixture(false);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto key = hashText(*fixture.hash);
    const auto paused = [&] { return item(latest(snapshots), key).state == QStringLiteral("Paused"); };
    const auto selection = [&] { return ui::DownloadTargets{target(snapshots, *fixture.hash)}; };
    QVERIFY(!bridge.pauseFor(selection(), 0));
    QVERIFY(bridge.pauseFor(selection(), 1));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && paused(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(!paused(), 10000);
    QVERIFY(saved(fixture).paused.empty());
    QTRY_VERIFY_WITH_TIMEOUT(item(latest(snapshots), key).actionMask & ui::downloadActionBit(Action::Pause), 10000);
    QVERIFY(bridge.pauseFor(selection(), 3));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && paused(), 5000);
    QVERIFY(bridge.downloadAction(selection(), Action::Resume));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !paused(), 5000);
    QVERIFY(bridge.downloadAction(selection(), Action::Pause));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && paused(), 5000);
    QTest::qWait(3500);
    QVERIFY(paused());
    QCOMPARE(saved(fixture).paused.size(), 1u);
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
  }

  void stoppedDownloadCanBePausedExplicitly_data() {
    QTest::addColumn<int>("route");
    QTest::addColumn<bool>("both");
    QTest::newRow("torrent-stopped") << 1 << false;
    QTest::newRow("context-stopped") << 2 << false;
    QTest::newRow("torrent-stopped-and-queued") << 1 << true;
    QTest::newRow("context-stopped-and-queued") << 2 << true;
  }
  void stoppedDownloadCanBePausedExplicitly() {
    QFETCH(int, route);
    QFETCH(bool, both);
    test::OwnedEngineFixture single(false), multi(true);
    appendMultifile(single, multi);
    editRow(single, 1, {{"state", "i75e"}});
    ui::LibraryWindow window;
    app::SessionBridge bridge;
    wire(window, bridge);
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    window.resize(1000, 900);
    window.show();
    QVERIFY(bridge.open(single.native(), single.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto opened = latest(snapshots)->revision;
    QVERIFY(bridge.refresh());
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > opened, 5000);
    const auto key = hashText(*single.hash);
    QCOMPARE(item(latest(snapshots), key).state, QStringLiteral("Stopped"));
    QVERIFY(item(latest(snapshots), key).actionMask & ui::downloadActionBit(Action::Pause));
    auto& table = window.incompleteTable();
    table.sortByColumn(0, Qt::AscendingOrder);
    QVERIFY(clickCommand(window, table, key, "classic-pause", route, both ? &bridge : nullptr));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && item(latest(snapshots), key).state == QStringLiteral("Paused"), 5000);
    QVERIFY(item(latest(snapshots), key).actionMask & ui::downloadActionBit(Action::Resume));
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
    QVERIFY(closed.first().at(1).toBool() && closed.first().at(2).toBool());
    const auto intent = saved(single);
    QCOMPARE(intent.paused.size(), both ? 2u : 1u);
    QVERIFY(std::ranges::any_of(intent.paused, [&](const auto& pause) { return pause.hash == *single.hash; }));
    QCOMPARE(row(intent, *single.hash).startup, core::StartupState::Stopped);
    QCOMPARE(row(intent, *multi.hash).startup, both ? core::StartupState::Stopped : core::StartupState::Queued);
  }

  void multiplePausedDownloadsSurviveReopen_data() {
    QTest::addColumn<int>("route");
    QTest::newRow("torrent-menu") << 1;
    QTest::newRow("context-menu") << 2;
  }
  void multiplePausedDownloadsSurviveReopen() {
    QFETCH(int, route);
    test::OwnedEngineFixture single(false, true), multi(true, true);
    appendMultifile(single, multi);
    MixedPartialPeer peer(single, multi, true);
    QTRY_VERIFY_WITH_TIMEOUT(peer.ready(), 30000);
    const auto first = hashText(*single.hash), second = hashText(*multi.hash);
    for (const bool reopening : {false, true}) {
      ui::LibraryWindow window;
      app::SessionBridge bridge;
      wire(window, bridge);
      QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
      QSignalSpy progress(&bridge, &app::SessionBridge::progressReady);
      QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
      QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
      window.resize(1000, 900);
      window.show();
      QVERIFY(bridge.open(single.native(), peer.port()));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
      if (!reopening) {
        QVERIFY(bridge.downloadAction({target(snapshots, *single.hash), target(snapshots, *multi.hash)}, Action::Start));
        QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && bothInOneDelivery(progress, first, second), 30000);
      } else {
        for (const auto& hash : {first, second}) {
          QCOMPARE(item(latest(snapshots), hash).state, QStringLiteral("Paused"));
        }
      }
      auto& table = window.incompleteTable();
      table.sortByColumn(0, Qt::AscendingOrder);
      QCOMPARE(table.model()->rowCount(), 2);
      const auto before = window.model().revision();
      QVERIFY(clickCommand(window, table, first, reopening ? "classic-resume" : "classic-pause", route, &bridge));
      QCOMPARE(requests.size(), 1);
      QCOMPARE(qvariant_cast<Action>(requests.first().at(1)), reopening ? Action::Resume : Action::Pause);
      const auto submitted = qvariant_cast<ui::DownloadTargets>(requests.first().at(0));
      QCOMPARE(submitted.size(), 2u);
      QVERIFY(submitted[0].generation > before);
      QCOMPARE(submitted[1].generation, submitted[0].generation);
      QVERIFY((submitted[0].hash == first && submitted[1].hash == second)
          || (submitted[1].hash == first && submitted[0].hash == second));
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > submitted[0].generation, 10000);
      const auto intent = saved(single);
      QCOMPARE(intent.paused.size(), reopening ? 0u : 2u);
      for (const auto& hash : {*single.hash, *multi.hash}) {
        QCOMPARE(row(intent, hash).startup, reopening ? core::StartupState::Queued : core::StartupState::Stopped);
      }
      if (reopening) {
        constexpr auto piece = MixedPartialPeer::PieceBytes;
        constexpr auto available = test::OwnedEngineFixture::PayloadBytes - piece;
        QCOMPARE(MixedPartialPeer::penultimate(single, single, true), QByteArray(piece, '\0'));
        QCOMPARE(MixedPartialPeer::penultimate(single, multi, false), QByteArray(piece, '\0'));
        const auto from = progress.size();
        peer.releasePenultimate();
        QTRY_VERIFY_WITH_TIMEOUT(completed(progress, first, from) >= available
            && completed(progress, second, from) >= available, 30000);
      }
      QVERIFY(bridge.closeSession());
      QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
      QVERIFY(closed.first().at(1).toBool() && closed.first().at(2).toBool());
      if (reopening) {
        constexpr auto piece = MixedPartialPeer::PieceBytes;
        QCOMPARE(MixedPartialPeer::penultimate(single, single, true),
            single.files.front().expected.last(2 * piece).first(piece));
        QCOMPARE(MixedPartialPeer::penultimate(single, multi, false),
            multi.files.back().expected.last(2 * piece).first(piece));
      }
    }
  }

  void manualPauseWithoutScheduler_data() {
    QTest::addColumn<bool>("listed");
    QTest::newRow("unrelated") << false;
    QTest::newRow("listed") << true;
  }
  void manualPauseWithoutScheduler() {
    QFETCH(bool, listed);
    test::OwnedEngineFixture fixture(false);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 30000);
    editRow(fixture, 0, {{"state", "i70e"}});
    const auto folder = fixture.profile + QStringLiteral("/plugins/SpeedScheduler");
    QVERIFY(QDir().mkpath(folder));
    test::write(folder + QStringLiteral("/plugin.properties"), "plugin.id=SpeedScheduler\nplugin.version=1.8\n");
    const auto path = folder + QStringLiteral("/PausedTorrents.conf");
    QByteArray grants("opaque survivor\r\n");
    if (listed) {
      auto key = hashText(*fixture.hash).toUpper().toLatin1();
      for (int i = 32; i > 0; i -= 8) { key.insert(i, ' '); }
      grants += key + "\n";
    }
    test::write(path, grants);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    messages.clear();
    QVERIFY(bridge.downloadAction({target(snapshots, *fixture.hash)}, Action::Pause));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && !messages.empty(), 10000);
    const auto message = messages.last().first().toString();
    if (listed) { QVERIFY2(message.contains(QStringLiteral("may resume this torrent")), qPrintable(message)); }
    else { QCOMPARE(message, QStringLiteral("Download command applied")); }
    QCOMPARE(item(latest(snapshots), hashText(*fixture.hash)).state, QStringLiteral("Paused"));
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
    QCOMPARE(test::read(path), grants);
    const auto intent = saved(fixture);
    QCOMPARE(intent.paused.size(), 1u);
    QCOMPARE(intent.paused.front().hash, *fixture.hash);
  }

  void stateCommandsThroughMenus_data() {
    QTest::addColumn<int>("route");
    QTest::newRow("torrent-menu") << 1;
    QTest::newRow("context-menu") << 2;
  }
  void stateCommandsThroughMenus() {
    QFETCH(int, route);
    test::OwnedEngineFixture fixture(false, true);
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 30000);
    editRow(fixture, 0, {{"state", "i70e"}});
    ui::LibraryWindow window;
    app::SessionBridge bridge;
    wire(window, bridge);
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    window.resize(1000, 900);
    window.show();
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto key = hashText(*fixture.hash);
    using State = core::StartupState;
    struct Step { const char* name; Action action; State state; bool forced; };
    for (const auto& step : {
        Step{"classic-start", Action::Start, State::Waiting, false},
        Step{"classic-stop", Action::Stop, State::Stopped, false},
        Step{"classic-queue", Action::Queue, State::Queued, false},
        Step{"classic-stop", Action::Stop, State::Stopped, false},
        Step{"classic-force-start", Action::ForceStart, State::Waiting, true},
        Step{"classic-cancel-force-start", Action::CancelForceStart, State::Waiting, false},
        Step{"classic-stop", Action::Stop, State::Stopped, false}}) {
      // A saved Stop can precede retirement of the live handle. Wait for
      // the row to offer the next command before opening the menu.
      auto& table = window.incompleteTable();
      table.setFocus();
      table.selectRow(0);
      auto* command = window.findChild<QAction*>(step.name);
      QVERIFY2(command, step.name);
      QTRY_VERIFY_WITH_TIMEOUT(command->isEnabled(), 15000);
      requests.clear();
      QVERIFY2(clickCommand(window, table, key, step.name, route), step.name);
      QCOMPARE(requests.size(), 1);
      QCOMPARE(qvariant_cast<Action>(requests.first().at(1)), step.action);
      const auto targets = qvariant_cast<ui::DownloadTargets>(requests.first().at(0));
      QCOMPARE(targets.size(), 1u);
      QCOMPARE(targets.front().hash, key);
      QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > targets.front().generation, 15000);
      const auto intent = saved(fixture);
      QCOMPARE(row(intent, *fixture.hash).startup, step.state);
      QCOMPARE(row(intent, *fixture.hash).forceStart, step.forced);
      QVERIFY(intent.paused.empty());
    }
    QVERIFY(bridge.closeSession());
    QTRY_COMPARE_WITH_TIMEOUT(closed.size(), 1, 15000);
    QVERIFY(closed.first().at(1).toBool());
    QVERIFY(closed.first().at(2).toBool());
  }

  void forceSeedCanPauseResumeAndStopThroughActualWindowActions_data() { menuCases(); }
  void forceSeedCanPauseResumeAndStopThroughActualWindowActions(){
    QFETCH(int, route);
    test::OwnedEngineFixture fixture(false);for(const auto& file:fixture.files){test::write(fixture.payload+'/'+file.relative,file.expected);}editRow(fixture,0,{{"state","i70e"},{"position","i1e"},{"completedbytes","i131072e"}});
    app::SessionBridge bridge;ui::LibraryWindow window;wire(window,bridge);window.resize(1000,800);window.show();QSignalSpy snapshots(&bridge,&app::SessionBridge::snapshotReady),requests(&window,&ui::LibraryWindow::downloadActionRequested),closed(&bridge,&app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(),fixture.port()));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&latest(snapshots),30000);QVERIFY(bridge.downloadAction({target(snapshots,*fixture.hash)},Action::ForceStart));QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy(),10000);const auto key=hashText(*fixture.hash);
    QTRY_VERIFY_WITH_TIMEOUT(item(latest(snapshots),key).state.startsWith(QStringLiteral("Forced Seeding")),15000);
    auto& table=window.completeTable();QVERIFY(table.model()->rowCount()==1);table.setFocus();table.selectRow(0);auto* pause=window.findChild<QAction*>("classic-pause");auto* resume=window.findChild<QAction*>("classic-resume");auto* stop=window.findChild<QAction*>("classic-stop");QVERIFY(pause&&resume&&stop);QTRY_VERIFY(pause->isEnabled());if (route == 0) { pause->trigger(); }
    else { QVERIFY(clickCommand(window, table, key, "classic-pause", route)); }
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&item(latest(snapshots),key).state==QStringLiteral("Paused"),10000);
    QTRY_VERIFY(resume->isEnabled());if (route == 0) { resume->trigger(); }
    else { QVERIFY(clickCommand(window, table, key, "classic-resume", route)); }
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&item(latest(snapshots),key).state.startsWith(QStringLiteral("Forced Seeding")),10000);QTRY_VERIFY(stop->isEnabled());stop->trigger();QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy()&&item(latest(snapshots),key).state==QStringLiteral("Stopped"),10000);QCOMPARE(requests.size(),3);
    QVERIFY(bridge.closeSession());QTRY_COMPARE_WITH_TIMEOUT(closed.size(),1,15000);auto lease=storage::ProfileLease::acquire(fixture.native());QVERIFY(lease);const auto intent=saved(fixture);const auto& final=row(intent,*fixture.hash);QCOMPARE(final.startup,core::StartupState::Stopped);QVERIFY(!final.forceStart);for(const auto& file:fixture.files){QCOMPARE(test::read(fixture.payload+'/'+file.relative),file.expected);}
  }
  void passivePhaseSnapshotCannotReleaseQueuedCommandBusyOwnership() {
    test::OwnedEngineFixture fixture(false, true);
    editRow(fixture, 0, {{"state", "i70e"}, {"maxdl", "i16384e"}});
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 30000);
    app::SessionBridge bridge;
    // This existing target-private gate releases on destruction BEFORE Bridge
    // joins, including every QVERIFY/exception exit. It does not forge alerts.
    test::accounting_fault::CallGate gate;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy telemetry(&bridge, &app::SessionBridge::progressReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto opened = latest(snapshots)->revision;
    QVERIFY(bridge.refresh()); QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > opened, 5000);
    auto previous = latest(snapshots)->revision;
    QVERIFY(bridge.downloadAction({target(snapshots, *fixture.hash)}, Action::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > previous, 10000);
    const auto hash = hashText(*fixture.hash);
    QTRY_VERIFY_WITH_TIMEOUT(completed(telemetry, hash) > 0 && gate.bound()
        && item(latest(snapshots), hash).state == QStringLiteral("Downloading"), 30000);
    bool armOnPauseResult = true, gateArmed = false, released = false;
    bool firstPhaseSeen = false, phaseHeldBusy = false;
    quint64 passiveRevision = 0;
    QString passiveState;
    QObject::connect(&bridge, &app::SessionBridge::snapshotReady, &bridge, [&](const ui::Presentation& snapshot) {
      if (armOnPauseResult && !bridge.busy()) {
        armOnPauseResult = false;
        gateArmed = gate.arm(test::accounting_fault::CallGate::Point::Pop);
      } else if (released && !firstPhaseSeen) {
        firstPhaseSeen = true; phaseHeldBusy = bridge.busy(); passiveRevision = snapshot->revision;
        passiveState = item(snapshot, hash).state;
      }
    });
    QVERIFY(bridge.downloadAction({target(snapshots, *fixture.hash)}, Action::Pause));
    QTRY_VERIFY_WITH_TIMEOUT(gateArmed && gate.entered(), 5000);
    QVERIFY(!bridge.busy());
    // pauseManaged sets manual intent synchronously, but sampleManaged changes
    // its phase only in the held poll. Thus the released idle poll MUST queue
    // its real Paused snapshot before this queued refresh can publish ready().
    QVERIFY(bridge.refresh()); QVERIFY(bridge.busy()); QVERIFY(!bridge.refresh());
    released = true; gate.release();
    QTRY_VERIFY_WITH_TIMEOUT(firstPhaseSeen, 5000);
    QVERIFY(phaseHeldBusy);
    QCOMPARE(passiveState, QStringLiteral("Paused"));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > passiveRevision, 5000);
    QCOMPARE(item(latest(snapshots), hash).state, QStringLiteral("Paused"));
    QVERIFY(bridge.closeSession()); QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 15000);
    QVERIFY(closed.first().at(1).toBool()); QVERIFY(closed.first().at(2).toBool());
    auto lease = storage::ProfileLease::acquire(fixture.native()); QVERIFY(lease);
  }

  void closeReportsActualCheckpointConflictAfterJoiningAndReleasingProfile() {
    test::OwnedEngineFixture fixture(false, true);
    editRow(fixture, 0, {{"state", "i70e"}, {"maxdl", "i16384e"}});
    QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 30000);
    app::SessionBridge bridge;
    QSignalSpy snapshots(&bridge, &app::SessionBridge::snapshotReady);
    QSignalSpy telemetry(&bridge, &app::SessionBridge::progressReady);
    QSignalSpy messages(&bridge, &app::SessionBridge::messageReady);
    QSignalSpy closed(&bridge, &app::SessionBridge::sessionClosed);
    QVERIFY(bridge.open(fixture.native(), fixture.port()));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots), 30000);
    const auto opened = latest(snapshots)->revision;
    QVERIFY(bridge.refresh()); QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > opened, 5000);
    const auto previous = latest(snapshots)->revision;
    QVERIFY(bridge.downloadAction({target(snapshots, *fixture.hash)}, Action::Start));
    QTRY_VERIFY_WITH_TIMEOUT(!bridge.busy() && latest(snapshots)->revision > previous, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(completed(telemetry, hashText(*fixture.hash)) > 0, 30000);
    const auto stateBefore = test::read(fixture.stateFile);
    // Deliberate non-cooperating edit of this GENERATED fixture: the managed
    // admission captured zero, so its fresh checkpoint must refuse 9001 rather
    // than overwrite it with an old baseline or claim successful persistence.
    editRow(fixture, 0, {{"downloaded", "i9001e"}});
    const auto external = test::read(inventoryPath(fixture));
    const auto messageCount = messages.count();
    bool warnedBeforeAck = false;
    QObject::connect(&bridge, &app::SessionBridge::sessionClosed, &bridge, [&](quint64, bool, bool) {
      for (qsizetype i = messageCount; i < messages.size(); ++i) {
        warnedBeforeAck = warnedBeforeAck || messages.at(i).at(0).toString().contains(
            QStringLiteral("Saved cumulative counters changed during managed admission"));
      }
    });
    QVERIFY(bridge.closeSession()); QTRY_COMPARE_WITH_TIMEOUT(closed.count(), 1, 15000);
    QVERIFY(warnedBeforeAck); QVERIFY(!bridge.busy());
    QVERIFY(closed.first().at(1).toBool()); QVERIFY(closed.first().at(2).toBool());
    QCOMPARE(test::read(inventoryPath(fixture)), external);
    QCOMPARE(test::read(fixture.stateFile), stateBefore); // Failed preflight cannot publish DONE or replace RECHECK.
    auto lease = storage::ProfileLease::acquire(fixture.native()); QVERIFY(lease);
    QVERIFY(!bridge.refresh());
  }
};
QTEST_MAIN(LibraryCommandsBridgeTests)
#include "library_commands_bridge_tests.moc"
