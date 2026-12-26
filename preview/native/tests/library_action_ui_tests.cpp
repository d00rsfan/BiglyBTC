#include "library_window.hpp"

#include <QAction>
#include <QApplication>
#include <QItemSelectionModel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QPointer>
#include <QProxyStyle>
#include <QSignalSpy>
#include <QScopeGuard>
#include <QSortFilterProxyModel>
#include <QTableView>
#include <QTabBar>
#include <QTabWidget>
#include <QSpinBox>
#include <QToolBar>
#include <QToolButton>
#include <QTimer>
#include <QtTest>

#include <array>
#include <algorithm>
#include <initializer_list>

namespace {
using namespace biglybtc;
using Action = core::DownloadAction;

std::shared_ptr<ui::LibraryPresentation> sample(quint64 revision, std::array<quint16, 4> masks) {
  auto value = std::make_shared<ui::LibraryPresentation>();
  value->revision = revision;
  const QStringList names{QStringLiteral("Alpha.bin"), QStringLiteral("Beta.bin"),
      QStringLiteral("Gamma.bin"), QStringLiteral("Delta complete.bin")};
  for (int row = 0; row < 4; ++row) {
    const auto hash = QStringLiteral("%1").arg(row + 1, 40, 16, QLatin1Char('0')).toUpper();
    value->items.push_back({.key = hash, .hash = hash, .name = names[row],
        .state = QStringLiteral("Downloading"), .bytes = 100, .completed = row == 3 ? 100 : 20,
        .received = 20, .sent = 0, .canContinue = true,
        .actionMask = masks[static_cast<std::size_t>(row)]});
  }
  return value;
}

bool selectRows(ui::LibraryWindow& window, std::initializer_list<int> sourceRows, bool focus = true) {
  auto& table = window.incompleteTable();
  auto* proxy = qobject_cast<QSortFilterProxyModel*>(table.model());
  if (!proxy || sourceRows.size() == 0) { return false; }
  if (focus) { table.setFocus(); QCoreApplication::processEvents(); }
  table.selectionModel()->clearSelection();
  bool first = true;
  for (const int row : sourceRows) {
    const auto index = proxy->mapFromSource(window.model().index(row, 0));
    if (!index.isValid()) { return false; }
    table.selectionModel()->select(index, QItemSelectionModel::Select | QItemSelectionModel::Rows);
    if (first) {
      table.selectionModel()->setCurrentIndex(index, QItemSelectionModel::NoUpdate);
      first = false;
    }
  }
  QCoreApplication::processEvents();
  return table.selectionModel()->selectedRows().size() == static_cast<qsizetype>(sourceRows.size());
}

QAction* action(ui::LibraryWindow& window, const char* name) {
  return window.findChild<QAction*>(QString::fromLatin1(name));
}

bool forceTrigger(QAction* value) {
  return value && QMetaObject::invokeMethod(value, "triggered", Qt::DirectConnection, Q_ARG(bool, false));
}

ui::DownloadTargets targets(ui::LibraryWindow& window, std::initializer_list<int> rows) {
  ui::DownloadTargets result;
  for (const int row : rows) {
    if (const auto target = window.model().targetAt(row)) { result.push_back(*target); }
  }
  return result;
}
} // namespace

class LibraryActionUiTests final : public QObject {
  Q_OBJECT
private slots:
  void repeatedToolbarUpdatesReuseIconsUntilStyleChanges() {
    struct Style final : QProxyStyle {
      QIcon standardIcon(StandardPixmap which, const QStyleOption* option,
                         const QWidget* widget) const override {
        if (which == SP_MediaPlay || which == SP_MediaStop || which == SP_MediaPause) {
          QPixmap image(16, 16);
          image.fill(which == SP_MediaPlay ? Qt::green : which == SP_MediaStop ? Qt::red : Qt::yellow);
          return QIcon(image);
        }
        return QProxyStyle::standardIcon(which, option, widget);
      }
    } first, second;
    ui::LibraryWindow window;
    window.setStyle(&first);
    window.setPresentation(sample(1, {ui::downloadActionBit(Action::Start),
        ui::downloadActionBit(Action::Stop), 0, 0}));
    window.show();
    auto* alias = action(window, "classic-start-stop");
    auto* pause = action(window, "classic-pause-resume");
    QVERIFY(alias && pause);
    QVERIFY(selectRows(window, {0}));
    QTRY_VERIFY(alias->isEnabled());
    const auto playKey = alias->icon().cacheKey();
    const auto pauseKey = pause->icon().cacheKey();
    QVERIFY(playKey && pauseKey);
    QVERIFY(selectRows(window, {1}));
    QTRY_VERIFY(alias->icon().cacheKey() != playKey);
    QCOMPARE(pause->icon().cacheKey(), pauseKey);
    QVERIFY(selectRows(window, {0}));
    QTRY_COMPARE(alias->icon().cacheKey(), playKey);
    window.setStyle(&second);
    QVERIFY(selectRows(window, {0}));
    QTRY_VERIFY(alias->icon().cacheKey() != playKey);
    QVERIFY(pause->icon().cacheKey() != pauseKey);
  }

  void progressBatchFollowsMultipleCompletedDownloads() {
    ui::LibraryWindow window;
    window.setPresentation(sample(7, {}));
    QVERIFY(selectRows(window, {0, 1}));
    const auto rows = targets(window, {0, 1});
    QCOMPARE(rows.size(), 2u);
    window.setTelemetryBatch({
        {rows[0], 100, 0, 10, QStringLiteral("Seeding")},
        {rows[1], 100, 0, 20, QStringLiteral("Seeding")}});
    QCOMPARE(&window.table(), &window.completeTable());
    QStringList selected;
    for (const auto& row : window.table().selectionModel()->selectedRows()) {
      selected.push_back(row.data(ui::LibraryModel::HashRole).toString());
    }
    selected.sort();
    QCOMPARE(selected, QStringList({rows[0].hash, rows[1].hash}));
  }

  void progressBatchKeepsSelectionAcrossSortAndCompletion() {
    ui::LibraryWindow window;
    window.setPresentation(sample(7, {}));
    window.incompleteTable().sortByColumn(4, Qt::DescendingOrder);
    QVERIFY(selectRows(window, {1}));
    const auto rows = targets(window, {0, 1, 2});
    QCOMPARE(rows.size(), 3u);
    auto stale = rows[1];
    --stale.generation;
    window.setTelemetryBatch({
        {rows[0], 50, 123, 0, QStringLiteral("Downloading")},
        {rows[1], 100, 0, 45, QStringLiteral("Seeding")},
        {rows[2], 30, 456, 0, QStringLiteral("Downloading")},
        {stale, 1, 1, 1, QStringLiteral("Stale")}});
    QCOMPARE(window.incompleteTable().model()->rowCount(), 2);
    QCOMPARE(window.completeTable().model()->rowCount(), 2);
    QCOMPARE(&window.table(), &window.completeTable());
    const auto selected = window.table().selectionModel()->selectedRows();
    QCOMPARE(selected.size(), 1);
    QCOMPARE(selected.front().data(ui::LibraryModel::HashRole).toString(), rows[1].hash);
    QCOMPARE(window.incompleteTable().model()->index(0, 0).data(ui::LibraryModel::HashRole).toString(), rows[2].hash);
    QCOMPARE(window.model().index(0, 4).data(Qt::UserRole).toLongLong(), 123);
    QCOMPARE(window.model().index(1, 1).data().toString(), QStringLiteral("Seeding"));
  }

  void zeroAndMissingSpeedsFollowOriginalCellsAndNumericSort(){
    auto view=std::make_shared<ui::LibraryPresentation>();view->revision=901;
    const std::array<std::optional<qint64>,4> upload{std::nullopt,qint64{0},qint64{9},qint64{2048}};
    const std::array<std::optional<qint64>,4> download{std::nullopt,qint64{0},qint64{2048},qint64{9}};
    for(int group=0;group<2;++group){for(int row=0;row<4;++row){ui::LibraryItem item;
      item.hash=QStringLiteral("%1").arg(group*4+row+1,40,16,QLatin1Char('0'));item.key=item.hash;item.name=QStringLiteral("Generated %1").arg(group*4+row);
      item.bytes=100;item.completed=group?100:20;item.assumedComplete=group!=0;item.liveUploadRate=upload[static_cast<std::size_t>(row)];item.liveDownloadRate=download[static_cast<std::size_t>(row)];view->items.push_back(std::move(item));}}
    ui::LibraryWindow window;window.setPresentation(view);
    for(auto* table:{&window.incompleteTable(),&window.completeTable()}){auto* sorted=qobject_cast<QSortFilterProxyModel*>(table->model());QVERIFY(sorted);QCOMPARE(sorted->rowCount(),4);
      for(const int column:{4,5}){for(int row=0;row<2;++row){const auto cell=sorted->index(row,column);QCOMPARE(cell.data(Qt::UserRole).toLongLong(),qint64{0});QCOMPARE(cell.data(Qt::UserRole).metaType().id(),int(QMetaType::LongLong));QVERIFY(cell.data(Qt::DisplayRole).toString().isEmpty());}
        for(const auto direction:{Qt::AscendingOrder,Qt::DescendingOrder}){sorted->sort(column,direction);std::vector<qint64> values;for(int row=0;row<4;++row){values.push_back(sorted->index(row,column).data(Qt::UserRole).toLongLong());}
          const std::vector<qint64> expected=direction==Qt::AscendingOrder?std::vector<qint64>{0,0,9,2048}:std::vector<qint64>{2048,9,0,0};QCOMPARE(values,expected);}
        sorted->sort(0,Qt::AscendingOrder);
      }
    }
    const auto target=window.model().targetAt(0);QVERIFY(target);QVERIFY(window.model().apply(ui::Telemetry{*target,20,0,0,QStringLiteral("Stopped")}));
    QVERIFY(window.model().data(window.model().index(0,4),Qt::DisplayRole).toString().isEmpty());QVERIFY(window.model().data(window.model().index(0,5),Qt::DisplayRole).toString().isEmpty());
  }
  void trackerErrorHasSafeTooltipAndStableSortText(){
    ui::LibraryModel model;auto value=sample(1,{0,0,0,0});value->items[0].originalValues[1]=QVariantMap{{QStringLiteral("text"),QStringLiteral("Tracker error")},{QStringLiteral("detail"),QStringLiteral("Generated failure <img src='ignored'>")}};QVERIFY(model.apply(value));auto cell=model.index(0,16);QCOMPARE(model.data(cell,Qt::DisplayRole).toString(),QStringLiteral("Tracker error"));QCOMPARE(model.data(cell,Qt::UserRole).toString(),QStringLiteral("Tracker error"));QVERIFY(model.data(cell,Qt::ToolTipRole).toString().contains(QStringLiteral("&lt;img")));
    auto recovered=sample(2,{0,0,0,0});recovered->items[0].originalValues[1]=QStringLiteral("Working");QVERIFY(model.apply(recovered));QVERIFY(model.data(cell,Qt::ToolTipRole).toString().isEmpty());
  }
  void librarySwarmCountsFollowConnectionsAndScrapeInBothTables() {
    const auto previous = QLocale();
    const auto restoreLocale = qScopeGuard([&] { QLocale::setDefault(previous); });
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
    auto view = sample(1, {0, 0, 0, 0});
    view->items.resize(2);
    view->items[0].assumedComplete = false;
    view->items[1].assumedComplete = true;
    for (auto& item : view->items) {
      item.swarmConnections = std::array{2, 3};
      item.originalValues[3] = 9;
      item.originalValues[4] = 1;
    }
    ui::LibraryWindow window;
    window.setPresentation(view);
    for (auto* table : {&window.incompleteTable(), &window.completeTable()}) {
      const auto* model = table->model();
      QCOMPARE(model->rowCount(), 1);
      QCOMPARE(model->index(0, 18).data().toString(), QStringLiteral("2(9)"));
      QCOMPARE(model->index(0, 19).data().toString(), QStringLiteral("3(1)"));
    }
    auto changed = std::make_shared<ui::LibraryPresentation>(*view);
    changed->revision = 2;
    changed->items[0].swarmConnections = std::array{0, 2};
    changed->items[0].originalValues[4].clear();
    changed->items[1].swarmConnections.reset();
    window.setPresentation(changed);
    const auto* incomplete = window.incompleteTable().model();
    const auto* complete = window.completeTable().model();
    QCOMPARE(incomplete->index(0, 18).data().toString(), QStringLiteral("0(9)"));
    QCOMPARE(incomplete->index(0, 19).data().toString(), QStringLiteral("2"));
    QCOMPARE(complete->index(0, 18).data().toString(), QStringLiteral("0(9)"));
    const auto target = window.model().targetAt(0);
    QVERIFY(target);
    window.setTelemetry({*target, 20, 0, 0, QStringLiteral("Downloading"), std::array{1, 4}});
    QCOMPARE(incomplete->index(0, 18).data().toString(), QStringLiteral("1(9)"));
    QCOMPARE(incomplete->index(0, 19).data().toString(), QStringLiteral("4"));
    QLocale::setDefault(QLocale(QLocale::Russian, QLocale::Russia));
    QCOMPARE(incomplete->index(0, 18).data().toString(), QStringLiteral("1 из 9"));
    QCOMPARE(complete->index(0, 18).data().toString(), QStringLiteral("9"));
  }
  void mainlineEstimateIsSeparateStateTooltipAndWithdrawsWithSnapshot(){
    ui::LibraryModel model;auto value=sample(1,{0,0,0,0});
    value->items[0].mainlineEstimate=ui::MainlineEstimateValues{3,7,123456};QVERIFY(model.apply(value));
    const auto state=model.index(0,1);const auto hint=model.data(state,Qt::ToolTipRole).toString();
    QVERIFY(hint.contains("3"));QVERIFY(hint.contains("7"));QVERIFY(hint.contains("Mainline"));QVERIFY(hint.contains("BEP33"));
    QCOMPARE(model.data(state,Qt::DisplayRole).toString(),QStringLiteral("Downloading"));
    auto withdrawn=sample(2,{0,0,0,0});QVERIFY(model.apply(withdrawn));QVERIFY(model.data(state,Qt::ToolTipRole).toString().isEmpty());
    auto invalid=sample(3,{0,0,0,0});invalid->items[0].mainlineEstimate=ui::MainlineEstimateValues{0,0,123456};QVERIFY(!model.apply(invalid));
  }
  void initTestCase() {
    QCOMPARE(QGuiApplication::platformName(), QStringLiteral("offscreen"));
    QApplication::setQuitOnLastWindowClosed(false);
    qRegisterMetaType<ui::DownloadTargets>();
    qRegisterMetaType<Action>();
  }

  void hybridCompanionUsesFreshSingleTargetAndRemainsPassive() {
    ui::LibraryWindow window;window.setPresentation(sample(91,{0,0,0,0}));window.beginColumnLayoutSession(901);window.show();
    QVERIFY(selectRows(window,{0}));auto* useV2=action(window,"classic-hybrid-v2");QVERIFY(useV2);
    QSignalSpy requests(&window,&ui::LibraryWindow::hybridCompanionRequested);QTRY_VERIFY(useV2->isEnabled());
    const auto capture=qEnvironmentVariable("BIGLYBTC_HYBRID_MENU_CAPTURE");
    if(!capture.isEmpty()) {
      auto* menu=qobject_cast<QMenu*>(useV2->parent());QVERIFY(menu);
      menu->show();QCoreApplication::processEvents();QVERIFY(menu->grab().save(capture));menu->hide();
    }
    useV2->trigger();QCOMPARE(requests.size(),1);QCOMPARE(qvariant_cast<ui::Target>(requests.first()[0]),targets(window,{0}).front());QVERIFY(requests.first()[1].toBool());
    window.setBusy(true);QVERIFY(forceTrigger(useV2));QCOMPARE(requests.size(),1);
    window.setBusy(false);QVERIFY(selectRows(window,{0,1}));QVERIFY(forceTrigger(useV2));QCOMPARE(requests.size(),1);
    QVERIFY(selectRows(window,{1}));window.setPresentation(sample(92,{0,0,0,0}));
    useV2->trigger();QCOMPARE(requests.size(),2);QCOMPARE(qvariant_cast<ui::Target>(requests.last()[0]).generation,quint64{92});
  }
  void hybridCompanionDirectReceiverMayDeleteWindow() {
    QPointer<ui::LibraryWindow> window=new ui::LibraryWindow;
    window->setPresentation(sample(93,{0,0,0,0}));window->beginColumnLayoutSession(903);window->show();QVERIFY(selectRows(*window,{0}));
    auto* useV1=action(*window,"classic-hybrid-v1");QVERIFY(useV1);QTRY_VERIFY(useV1->isEnabled());
    unsigned calls=0;connect(window,&ui::LibraryWindow::hybridCompanionRequested,this,[&](ui::Target target,bool v2){
      ++calls;QCOMPARE(target.generation,quint64{93});QVERIFY(!v2);delete window.data();
    });
    useV1->trigger();QVERIFY(window.isNull());QCOMPARE(calls,1U);
  }
  void eachCommandRoutesWholeSelection_data() {
    QTest::addColumn<int>("ordinal");
    QTest::addColumn<QByteArray>("id");
    const std::array<const char*, 10> ids{"classic-start", "classic-stop", "classic-pause", "classic-resume",
        "classic-queue", "classic-force-start", "classic-top", "classic-up", "classic-down", "classic-bottom"};
    for (std::size_t i = 0; i < ids.size(); ++i) {
      QTest::newRow(ids[i]) << static_cast<int>(i) << QByteArray(ids[i]);
    }
  }
  void eachCommandRoutesWholeSelection() {
    QFETCH(int, ordinal);
    QFETCH(QByteArray, id);
    const auto command = static_cast<Action>(ordinal);
    const auto mask = ui::downloadActionBit(command);
    ui::LibraryWindow window;
    window.setPresentation(sample(17, {mask, mask, 0, 0}));
    window.show();
    QVERIFY(selectRows(window, {1, 0}));
    auto* item = action(window, id.constData());
    QVERIFY(item);
    QTRY_VERIFY(item->isEnabled());
    auto* menu = window.findChild<QMenu*>(QStringLiteral("classic-torrent-menu"));
    QVERIFY(menu);
    QVERIFY(menu->actions().contains(item));
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    const auto expected = targets(window, {0, 1});
    item->trigger();
    QCOMPARE(requests.count(), 1);
    QVERIFY(qvariant_cast<ui::DownloadTargets>(requests.first().at(0)) == expected);
    QCOMPARE(qvariant_cast<Action>(requests.first().at(1)), command);
    QCOMPARE(expected.size(), std::size_t{2});
    for (const auto& target : expected) { QCOMPARE(target.generation, quint64{17}); }
  }

  void unsupportedMemberNeverDispatchesPartialSelection() {
    ui::LibraryWindow window;
    const auto start = ui::downloadActionBit(Action::Start);
    window.setPresentation(sample(1, {start, 0, start, 0}));
    window.show();
    QVERIFY(selectRows(window, {0, 1}));
    auto* item = action(window, "classic-start");
    QVERIFY(item);
    QTRY_VERIFY(!item->isEnabled());
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    QVERIFY(forceTrigger(item));
    QVERIFY(forceTrigger(action(window, "classic-start-stop")));
    QCOMPARE(requests.count(), 0);
    QVERIFY(selectRows(window, {0, 2}));
    QTRY_VERIFY(item->isEnabled());
    item->trigger();
    QCOMPARE(requests.count(), 1);
    QVERIFY(qvariant_cast<ui::DownloadTargets>(requests.first().at(0)) == targets(window, {0, 2}));
  }

  void transfersAllIncludesFilteredAndCompleteRows() {
    ui::LibraryWindow window;
    const auto start = ui::downloadActionBit(Action::Start);
    const auto stop = ui::downloadActionBit(Action::Stop);
    window.setPresentation(sample(9, {start, stop, start, start}));
    window.show();
    window.filter().setText(QStringLiteral("Alpha"));
    QCoreApplication::processEvents();
    QCOMPARE(window.incompleteTable().model()->rowCount(), 1);
    QCOMPARE(window.completeTable().model()->rowCount(), 0);
    auto* startAll = action(window, "classic-start-all");
    auto* stopAll = action(window, "classic-stop-all");
    QVERIFY(startAll && stopAll);
    auto* menu = window.findChild<QMenu*>(QStringLiteral("classic-transfers-menu"));
    QVERIFY(menu && menu->actions().contains(startAll) && menu->actions().contains(stopAll));
    QTRY_VERIFY(startAll->isEnabled() && stopAll->isEnabled());
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    startAll->trigger();
    stopAll->trigger();
    QCOMPARE(requests.count(), 2);
    QVERIFY(qvariant_cast<ui::DownloadTargets>(requests.at(0).at(0)) == targets(window, {0, 2, 3}));
    QVERIFY(qvariant_cast<ui::DownloadTargets>(requests.at(1).at(0)) == targets(window, {1}));
    QCOMPARE(qvariant_cast<Action>(requests.at(0).at(1)), Action::Start);
    QCOMPARE(qvariant_cast<Action>(requests.at(1).at(1)), Action::Stop);
  }

  void toolbarAndContextReuseTheCommandObjects() {
    ui::LibraryWindow window;
    const auto start = ui::downloadActionBit(Action::Start);
    window.setPresentation(sample(1, {start, start, 0, 0}));
    window.show();
    QVERIFY(selectRows(window, {0, 1}));
    auto* alias = action(window, "classic-start-stop");
    auto* startItem = action(window, "classic-start");
    QVERIFY(alias && startItem);
    QTRY_VERIFY(alias->isEnabled());
    auto* toolbar = window.findChild<QToolBar*>(QStringLiteral("classic-toolbar"));
    QVERIFY(toolbar && toolbar->actions().contains(alias));
    auto* pauseAlias = action(window, "classic-pause-resume");
    QVERIFY(pauseAlias && toolbar->actions().contains(pauseAlias));
    auto* torrent = window.findChild<QMenu*>(QStringLiteral("classic-torrent-menu"));
    QVERIFY(torrent);
    QVERIFY(!torrent->actions().contains(alias));
    QVERIFY(!torrent->actions().contains(pauseAlias));
    for (const auto* id : {"classic-start", "classic-stop", "classic-pause", "classic-resume"}) {
      QCOMPARE(torrent->actions().count(action(window, id)), 1);
    }
    auto* button = qobject_cast<QToolButton*>(toolbar->widgetForAction(alias));
    QVERIFY(button);
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    QTest::mouseClick(button, Qt::LeftButton);
    QCOMPARE(requests.count(), 1);
    bool shared = false;
    QTimer::singleShot(0, &window, [&] {
      auto* menu = window.findChild<QMenu*>(QStringLiteral("classic-torrent-context"));
      if (!menu) { return; }
      QCoreApplication::processEvents();
      shared = !menu->actions().contains(alias) && menu->actions().contains(startItem)
          && startItem->isEnabled();
      if (shared) { startItem->trigger(); }
      menu->close();
    });
    auto& table = window.incompleteTable();
    const auto point = table.visualRect(table.currentIndex()).center();
    QVERIFY(QMetaObject::invokeMethod(&table, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, point)));
    QVERIFY(shared);
    QCOMPARE(requests.count(), 2);
    QVERIFY(qvariant_cast<ui::DownloadTargets>(requests.at(1).at(0)) == targets(window, {0, 1}));
  }

  void torrentSubmenusKeepSelection() {
    const auto original = QLocale();
    const auto restore = qScopeGuard([original] { QLocale::setDefault(original); });
    QLocale::setDefault(QLocale(QLocale::Russian));
    ui::LibraryWindow window;
    window.beginColumnLayoutSession(1);
    const auto pause = ui::downloadActionBit(Action::Pause);
    window.setPresentation(sample(1, {pause, pause, 0, 0}));
    window.show();
    QVERIFY(selectRows(window, {0}));
    auto* menu = window.findChild<QMenu*>("classic-torrent-menu");
    QVERIFY(menu);
    auto* timed = menu->findChild<QAction*>("classic-pause-15");
    auto* rates = menu->findChild<QMenu*>("classic-speed-limits");
    auto* network = menu->findChild<QMenu*>("classic-network");
    QVERIFY(timed && rates && network);
    QCOMPARE(network->title(), QStringLiteral("Сеть"));
    QSignalSpy requests(&window, &ui::LibraryWindow::timedPauseRequested);
    menu->popup(window.pos());
    timed->trigger();
    QCOMPARE(requests.size(), 1);
    QCOMPARE(requests.first().at(1).toInt(), 900);
    QCOMPARE(qvariant_cast<ui::DownloadTargets>(requests.first().at(0)), targets(window, {0}));
    QVERIFY(selectRows(window, {1}));
    timed->trigger();
    QCOMPARE(requests.size(), 1);
    const int before = window.detailTabs().currentIndex();
    network->actions().first()->trigger();
    QCOMPARE(window.detailTabs().currentIndex(), before);
    menu->close();
    menu->popup(window.pos());
    network->actions().first()->trigger();
    QCOMPARE(window.detailTabs().currentWidget()->property("inspection-section").toInt(),
             int(engine::InspectionSection::Privacy));
    menu->close();
    menu->popup(window.pos());
    rates->actions().last()->trigger();
    QCOMPARE(window.detailTabs().currentWidget()->property("inspection-section").toInt(),
             int(engine::InspectionSection::Options));
    auto* upload = window.findChild<QSpinBox*>("torrent-upload-limit");
    QVERIFY(upload && upload->isReadOnly());
    menu->close();
  }

  void expandedPopupKeepsSharedCommandsAndSelection_data() {
    QTest::addColumn<bool>("rtl");
    QTest::newRow("left-to-right") << false;
    QTest::newRow("right-to-left") << true;
  }
  void expandedPopupKeepsSharedCommandsAndSelection() {
    QFETCH(bool, rtl);
    const auto original = QApplication::layoutDirection();
    const auto restore = qScopeGuard([original] { QApplication::setLayoutDirection(original); });
    QApplication::setLayoutDirection(rtl ? Qt::RightToLeft : Qt::LeftToRight);
    ui::LibraryWindow window;
    window.beginColumnLayoutSession(1);
    const auto pause = ui::downloadActionBit(Action::Pause);
    auto snapshot = sample(1, {pause, pause, 0, 0});
    snapshot->expandedTorrentMenu = true;
    window.setPresentation(snapshot);
    window.resize(1000, 850);
    window.show();
    QVERIFY(selectRows(window, {0, 1}));
    auto* command = action(window, "classic-pause");
    auto* torrent = window.findChild<QMenu*>("classic-torrent-menu");
    QVERIFY(torrent && command);
    QTRY_VERIFY(command->isEnabled());
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    const auto expected = targets(window, {0, 1});
    auto& table = window.incompleteTable();
    QTimer::singleShot(0, &window, [&] {
      auto* menu = window.findChild<QMenu*>("classic-torrent-context");
      QVERIFY(menu);
      const auto close = qScopeGuard([&] { menu->close(); });
      auto* tabs = menu->findChild<QTabBar*>("torrent-menu-tabs");
      QVERIFY(tabs && tabs->isVisible());
      QCOMPARE(tabs->count(), 4);
      QCOMPARE(tabs->currentIndex(), 0);
      QCOMPARE(menu->actions().count(command), 1);
      const auto buttons = menu->findChildren<QToolButton*>();
      QVERIFY(std::ranges::any_of(buttons, [command](auto* button) {
        return button->defaultAction() == command && !button->icon().isNull();
      }));
      QVERIFY(!menu->findChild<QMenu*>("classic-pause-for")->menuAction()->isEnabled());
      const auto capture = qEnvironmentVariable("BIGLYBTC_EXPANDED_MENU_CAPTURE");
      if (!rtl && !capture.isEmpty()) { QVERIFY(menu->grab().save(capture)); }
      QTest::mouseClick(tabs, Qt::LeftButton, Qt::NoModifier, tabs->tabRect(1).center());
      QCOMPARE(tabs->currentIndex(), 1);
      QVERIFY(menu->actions().contains(&window.filesAction()));
      QVERIFY(!menu->actions().contains(command));
      QVERIFY(torrent->actions().contains(command) && command->isVisible());
      QTest::keyClick(menu, Qt::Key_Tab);
      QCOMPARE(tabs->currentIndex(), 2);
      auto* categories = menu->findChild<QMenu*>("classic-context-category");
      QVERIFY(categories && menu->actions().contains(categories->menuAction()));
      menu->setActiveAction(categories->menuAction());
      QTest::keyClick(menu, rtl ? Qt::Key_Left : Qt::Key_Right);
      QCoreApplication::processEvents();
      QVERIFY(categories->isVisible());
      QCOMPARE(tabs->currentIndex(), 2);
      QTest::keyClick(categories, Qt::Key_Escape);
      QTest::keyClick(menu, Qt::Key_Tab);
      QCOMPARE(tabs->currentIndex(), 3);
      QVERIFY(menu->actions().contains(action(window, "classic-find-swarm-tags")));
      QTest::keyClick(menu, Qt::Key_Tab);
      QCOMPARE(tabs->currentIndex(), 0);
      QCOMPARE(menu->actions().count(command), 1);
      QVERIFY(menu->isVisible() && command->isEnabled());
      const auto rect = menu->actionGeometry(command);
      QVERIFY(rect.isValid() && menu->rect().contains(rect.center()));
      if (rtl) {
        const auto button = std::ranges::find_if(buttons, [command](auto* b) { return b->defaultAction() == command; });
        QTest::mouseClick(*button, Qt::LeftButton);
      } else {
        QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, rect.center());
      }
    });
    table.customContextMenuRequested(table.visualRect(table.currentIndex()).center());
    QCOMPARE(requests.size(), 1);
    QCOMPARE(qvariant_cast<Action>(requests.first().at(1)), Action::Pause);
    QCOMPARE(qvariant_cast<ui::DownloadTargets>(requests.first().at(0)), expected);
  }

  void ordinaryPopupGroupsCommandsAndNavigatesCategories() {
    ui::LibraryWindow window;
    window.beginColumnLayoutSession(1);
    window.setPresentation(sample(1, {}));
    window.resize(1000, 850);
    window.show();
    QVERIFY(selectRows(window, {0}));
    bool ordered = false, navigated = false;
    QTimer::singleShot(0, &window, [&] {
      auto* menu = window.findChild<QMenu*>("classic-torrent-context");
      if (!menu) { return; }
      const auto close = qScopeGuard([&] { menu->close(); });
      auto* advanced = menu->findChild<QMenu*>("classic-context-advanced");
      auto* categories = menu->findChild<QMenu*>("classic-context-category");
      auto* tags = menu->findChild<QMenu*>("classic-context-tags");
      if (!advanced || !categories || !tags) { return; }
      const auto items = menu->actions();
      qsizetype previous = -1;
      for (auto* item : {advanced->menuAction(), categories->menuAction(), tags->menuAction(),
                         action(window, "classic-queue"), action(window, "classic-force-start"),
                         action(window, "classic-pause"), action(window, "classic-stop"),
                         action(window, "classic-force-recheck"), action(window, "classic-remove"),
                         action(window, "classic-delete-data")}) {
        const auto index = items.indexOf(item);
        if (index <= previous || items.count(item) != 1) { return; }
        previous = index;
      }
      for (const auto* id : {"classic-top", "classic-up", "classic-down", "classic-bottom",
                             "classic-move-data", "classic-set-data-location"}) {
        if (!advanced->actions().contains(action(window, id))) { return; }
      }
      ordered = true;
      menu->setActiveAction(categories->menuAction());
      QTest::keyClick(menu, Qt::Key_Right);
      QCoreApplication::processEvents();
      navigated = categories->isVisible() && categories->findChild<QAction*>("category-load-selection");
      if (categories->isVisible()) { QTest::keyClick(categories, Qt::Key_Escape); }
    });
    auto& table = window.incompleteTable();
    table.customContextMenuRequested(table.visualRect(table.currentIndex()).center());
    QVERIFY(ordered);
    QVERIFY(navigated);
  }

  void contextCommandsSurviveFreshSnapshots_data() {
    QTest::addColumn<bool>("multiple");
    QTest::newRow("single-torrent") << false;
    QTest::newRow("multiple-torrents") << true;
  }
  void contextCommandsSurviveFreshSnapshots() {
    QFETCH(bool, multiple);
    ui::LibraryWindow window;window.beginColumnLayoutSession(1);
    const auto start = ui::downloadActionBit(Action::Start);
    window.setPresentation(sample(1, {start,start,start,start}));window.show();
    QVERIFY(multiple ? selectRows(window,{0,1}) : selectRows(window,{0}));
    QStringList intended;for(const auto& target:targets(window,multiple?std::initializer_list<int>{0,1}:std::initializer_list<int>{0})){intended.push_back(target.hash);}intended.sort();
    QSignalSpy requests(&window,&ui::LibraryWindow::downloadActionRequested);
    bool visited=false,remainedEnabled=true;
    QTimer::singleShot(0,&window,[&]{
      auto* menu=window.findChild<QMenu*>(QStringLiteral("classic-torrent-context"));if(!menu){return;}visited=true;
      for(quint64 revision=2;revision<=4;++revision){auto next=sample(revision,{start,start,start,start});if(revision%2==0){std::reverse(next->items.begin(),next->items.end());}window.setPresentation(next);QCoreApplication::processEvents();remainedEnabled=remainedEnabled&&action(window,"classic-start")->isEnabled();if(!multiple){remainedEnabled=remainedEnabled&&window.continueAction().isEnabled()&&window.filesAction().isEnabled();}}
      action(window,"classic-start")->trigger();menu->close();
    });
    auto& table=window.incompleteTable();const auto point=table.visualRect(table.currentIndex()).center();
    QVERIFY(QMetaObject::invokeMethod(&table,"customContextMenuRequested",Qt::DirectConnection,Q_ARG(QPoint,point)));
    QVERIFY(visited);QVERIFY(remainedEnabled);QCOMPARE(requests.size(),1);
    const auto submitted=qvariant_cast<ui::DownloadTargets>(requests.first()[0]);QStringList actual;
    for(const auto& target:submitted){actual.push_back(target.hash);QCOMPARE(target.generation,quint64{4});}actual.sort();QCOMPARE(actual,intended);
  }

  void openMenuDoesNotRetarget_data() {
    QTest::addColumn<int>("change");
    QTest::newRow("new-selection") << 0;
    QTest::newRow("new-profile") << 1;
    QTest::newRow("removed-torrent") << 2;
    QTest::newRow("permission-revoked") << 3;
  }
  void openMenuDoesNotRetarget() {
    QFETCH(int, change);
    ui::LibraryWindow window;window.beginColumnLayoutSession(1);
    const auto start = ui::downloadActionBit(Action::Start);
    window.setPresentation(sample(1, {start,start,start,start}));window.show();
    QVERIFY(selectRows(window,{0,1}));
    QSignalSpy requests(&window,&ui::LibraryWindow::downloadActionRequested);
    bool visited=false,invoked=false;
    QTimer::singleShot(0,&window,[&]{
      auto* menu=window.findChild<QMenu*>(QStringLiteral("classic-torrent-context"));if(!menu){return;}visited=true;
      if(change==0){selectRows(window,{2},false);}
      else if(change==1){window.beginColumnLayoutSession(2);window.setPresentation(sample(2,{start,start,start,start}));}
      else if(change==2){auto next=sample(2,{start,start,start,start});next->items.erase(next->items.begin());window.setPresentation(next);}
      else{window.setPresentation(sample(2,{}));}
      QCoreApplication::processEvents();invoked=forceTrigger(action(window,"classic-start"));menu->close();
    });
    auto& table=window.incompleteTable();const auto point=table.visualRect(table.currentIndex()).center();
    QVERIFY(QMetaObject::invokeMethod(&table,"customContextMenuRequested",Qt::DirectConnection,Q_ARG(QPoint,point)));
    QVERIFY(visited&&invoked);QCOMPARE(requests.count(),0);
  }
  void stopForceSeedSurvivesSnapshotBeforeQueuedActionPaint(){
    ui::LibraryWindow window;window.beginColumnLayoutSession(1);window.resize(1000,800);const auto stop=ui::downloadActionBit(Action::Stop);auto first=sample(1,{stop,stop,stop,stop});for(auto& item:first->items){item.state=QStringLiteral("Force Seeding");}window.setPresentation(first);window.show();
    auto& table=window.completeTable();auto* proxy=qobject_cast<QSortFilterProxyModel*>(table.model());QVERIFY(proxy);auto index=proxy->mapFromSource(window.model().index(3,0));QVERIFY(index.isValid());table.setFocus();table.selectionModel()->select(index,QItemSelectionModel::ClearAndSelect|QItemSelectionModel::Rows);table.selectionModel()->setCurrentIndex(index,QItemSelectionModel::NoUpdate);QCoreApplication::processEvents();auto* command=action(window,"classic-stop");QVERIFY(command&&command->isEnabled());QSignalSpy requests(&window,&ui::LibraryWindow::downloadActionRequested);
    bool visited=false,hasAlias=false;QTimer::singleShot(0,&window,[&]{auto* menu=window.findChild<QMenu*>(QStringLiteral("classic-torrent-context"));if(!menu){return;}visited=true;hasAlias=menu->actions().contains(action(window,"classic-start-stop"))||menu->actions().contains(action(window,"classic-pause-resume"));auto next=sample(2,{stop,stop,stop,stop});for(auto& item:next->items){item.state=QStringLiteral("Force Seeding");}window.setPresentation(next);command->trigger();menu->close();});
    QMetaObject::invokeMethod(&table,"customContextMenuRequested",Qt::DirectConnection,Q_ARG(QPoint,table.visualRect(index).center()));QVERIFY(visited);QVERIFY(!hasAlias);QCOMPARE(requests.size(),1);QCOMPARE(qvariant_cast<ui::DownloadTargets>(requests[0][0]).front().generation,quint64{2});QCOMPARE(qvariant_cast<Action>(requests[0][1]),Action::Stop);
    QCoreApplication::processEvents();QCOMPARE(action(window,"classic-start-stop")->text(),QStringLiteral("Stop"));QVERIFY(!action(window,"classic-start-stop")->icon().isNull());
  }
  void contextCommandsUseFreshEligibility() {
    ui::LibraryWindow window;window.beginColumnLayoutSession(1);
    const auto start=ui::downloadActionBit(Action::Start),stop=ui::downloadActionBit(Action::Stop);
    window.setPresentation(sample(1,{start,0,0,0}));window.show();QVERIFY(selectRows(window,{0}));
    const auto intended=targets(window,{0}).front().hash;QSignalSpy requests(&window,&ui::LibraryWindow::downloadActionRequested);
    bool visited=false,correct=false;
    QTimer::singleShot(0,&window,[&]{
      auto* menu=window.findChild<QMenu*>(QStringLiteral("classic-torrent-context"));if(!menu){return;}visited=true;
      window.setPresentation(sample(2,{stop,0,0,0}));QCoreApplication::processEvents();
      correct=!action(window,"classic-start")->isEnabled()&&action(window,"classic-stop")->isEnabled();
      forceTrigger(action(window,"classic-start"));action(window,"classic-stop")->trigger();menu->close();
    });
    auto& table=window.incompleteTable();const auto point=table.visualRect(table.currentIndex()).center();
    QVERIFY(QMetaObject::invokeMethod(&table,"customContextMenuRequested",Qt::DirectConnection,Q_ARG(QPoint,point)));
    QVERIFY(visited&&correct);QCOMPARE(requests.size(),1);QCOMPARE(qvariant_cast<Action>(requests.first()[1]),Action::Stop);
    const auto submitted=qvariant_cast<ui::DownloadTargets>(requests.first()[0]);QCOMPARE(submitted.size(),std::size_t{1});QCOMPARE(submitted.front().hash,intended);QCOMPARE(submitted.front().generation,quint64{2});
  }

  void explicitPermissionsBusyAndOfflineAreIndependentOfSavedNames() {
    ui::LibraryWindow window;
    window.setPresentation(sample(1, {}));
    window.show();
    QVERIFY(selectRows(window, {0}));
    auto* start = action(window, "classic-start");
    QVERIFY(start);
    QTRY_VERIFY(!start->isEnabled());
    QVERIFY(window.continueAction().isEnabled());
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    QSignalSpy oldContinue(&window, &ui::LibraryWindow::continueRequested);
    QVERIFY(forceTrigger(start));
    QCOMPARE(requests.count(), 0);
    const auto mask = ui::downloadActionBit(Action::Start);
    window.setPresentation(sample(2, {mask, 0, 0, 0}));
    QTRY_VERIFY(start->isEnabled());
    window.setBusy(true);
    QVERIFY(forceTrigger(start));
    QCOMPARE(requests.count(), 0);
    window.setBusy(false);
    QCoreApplication::processEvents();
    window.setOfflinePreview(true);
    QVERIFY(forceTrigger(start));
    QCOMPARE(requests.count(), 0);
    // The old isolated Continue action keeps its existing contract.
    window.continueAction().trigger();
    QCOMPARE(oldContinue.count(), 1);
    window.setOfflinePreview(false);
    QCoreApplication::processEvents();
    QTRY_VERIFY(start->isEnabled());
    start->trigger();
    QCOMPARE(requests.count(), 1);
  }

  void invalidCapabilitiesAndAmbiguousTargetsFailClosed() {
    ui::LibraryWindow window;
    const auto start = ui::downloadActionBit(Action::Start);
    window.setPresentation(sample(1, {start, 0, 0, 0}));
    window.show();
    QVERIFY(selectRows(window, {0}));
    auto invalid = sample(2, {quint16{1} << 15, 0, 0, 0});
    window.setPresentation(invalid);
    QCOMPARE(window.model().revision(), quint64{1});
    auto ambiguous = sample(3, {start, start, start, 0});
    ambiguous->items[1].hash = ambiguous->items[0].hash;
    window.setPresentation(ambiguous);
    QVERIFY(selectRows(window, {0, 2}));
    QCoreApplication::processEvents();
    auto* startItem = action(window, "classic-start");
    auto* all = action(window, "classic-start-all");
    QVERIFY(startItem && all);
    QVERIFY(!startItem->isEnabled());
    QVERIFY(!all->isEnabled());
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    QVERIFY(forceTrigger(startItem));
    QVERIFY(forceTrigger(all));
    QCOMPARE(requests.count(), 0);
    QCOMPARE(ui::downloadActionBit(static_cast<Action>(255)), quint16{0});
    QCOMPARE(window.model().permittedActions({QStringLiteral("missing"), 3}), quint16{0});
    QCOMPARE(window.model().permittedActionsAt(-1), quint16{0});
  }

  void actionPropertyCallbacksCannotResumeOldState() {
    ui::LibraryWindow window;
    auto* start = action(window, "classic-start");
    auto* stop = action(window, "classic-stop");
    QVERIFY(start && stop);
    bool rebound = false;
    connect(start, &QAction::changed, &window, [&] {
      if (!rebound && start->isEnabled()) {
        rebound = true;
        const auto mask = ui::downloadActionBit(Action::Stop);
        window.setPresentation(sample(2, {mask, 0, 0, 0}));
      }
    });
    const auto mask = ui::downloadActionBit(Action::Start);
    window.setPresentation(sample(1, {mask, 0, 0, 0}));
    QTRY_VERIFY(rebound && !start->isEnabled() && stop->isEnabled());
    QSignalSpy requests(&window, &ui::LibraryWindow::downloadActionRequested);
    QVERIFY(forceTrigger(start));
    stop->trigger();
    QCOMPARE(requests.count(), 1);
    QCOMPARE(qvariant_cast<ui::DownloadTargets>(requests.first().at(0)).front().generation, quint64{2});

    QPointer<ui::LibraryWindow> doomed = new ui::LibraryWindow;
    auto* doomedStart = action(*doomed, "classic-start");
    QVERIFY(doomedStart);
    connect(doomedStart, &QAction::changed, doomed, [doomed, doomedStart] {
      if (doomed && doomedStart->isEnabled()) { delete doomed.data(); }
    });
    doomed->setPresentation(sample(1, {mask, 0, 0, 0}));
    QTRY_VERIFY(doomed.isNull());
  }

  void dispatchReentryCannotSubmitTwiceOrMutateCapturedTargets() {
    ui::LibraryWindow window;
    const auto mask = static_cast<quint16>(ui::downloadActionBit(Action::Start) | ui::downloadActionBit(Action::Queue));
    window.setPresentation(sample(1, {mask, 0, 0, 0}));
    window.show();
    QVERIFY(selectRows(window, {0}));
    auto* start = action(window, "classic-start");
    auto* queue = action(window, "classic-queue");
    QVERIFY(start && queue);
    QTRY_VERIFY(start->isEnabled() && queue->isEnabled());
    int calls = 0;
    ui::DownloadTargets first;
    connect(&window, &ui::LibraryWindow::downloadActionRequested, &window,
        [&](ui::DownloadTargets submitted, Action) {
      ++calls;
      if (calls != 1) { return; }
      first = std::move(submitted);
      queue->trigger();
      window.setPresentation(sample(2, {mask, 0, 0, 0}));
    });
    start->trigger();
    QCOMPARE(calls, 1);
    QCOMPARE(first.size(), std::size_t{1});
    QCOMPARE(first.front().generation, quint64{1});
    QCoreApplication::processEvents();
    QTRY_VERIFY(queue->isEnabled());
    queue->trigger();
    QCOMPARE(calls, 2);
    QCOMPARE(first.front().generation, quint64{1});
  }
  void dispatchAllowsOwnerDeletionWithoutASecondPublication() {
    QPointer<ui::LibraryWindow> window = new ui::LibraryWindow;
    const auto start = ui::downloadActionBit(Action::Start);
    window->setPresentation(sample(1, {start, 0, 0, 0}));
    auto* item = action(*window, "classic-start");
    QVERIFY(item);
    QTRY_VERIFY(item->isEnabled());
    int calls = 0;
    ui::DownloadTargets submitted;
    connect(window.data(), &ui::LibraryWindow::downloadActionRequested, this,
        [&](ui::DownloadTargets value, Action command) {
      ++calls;
      submitted = std::move(value);
      QCOMPARE(command, Action::Start);
      delete window.data();
    });
    item->trigger();
    QVERIFY(window.isNull());
    QCOMPARE(calls, 1);
    QCOMPARE(submitted.size(), std::size_t{1});
    QCOMPARE(submitted.front().generation, quint64{1});
    QCoreApplication::processEvents();
    QCOMPARE(calls, 1);
  }
};
QTEST_MAIN(LibraryActionUiTests)
#include "library_action_ui_tests.moc"
