// SPDX-License-Identifier: GPL-2.0-or-later
#include "ndt7_measurement.hpp"
#include "ndt7_controls.hpp"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>
#include <QDialog>
#include <QMainWindow>
#include <QMenuBar>
#include <QPushButton>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

using namespace biglybtc;

class Ndt7Tests final : public QObject {
  Q_OBJECT
private:
  static media::MediaProgram helper(const char* key) {
    const auto executable = qEnvironmentVariable(key);
    QFile file(executable);
    if (!file.open(QIODevice::ReadOnly)) { qFatal("Cannot open the generated helper"); }
    return {executable,QCryptographicHash::hash(file.readAll(),QCryptographicHash::Sha256)};
  }

private slots:
#ifdef Q_OS_WIN
  void stagedHelperHasNtfsExecutePermission() {
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto executable = directory.filePath(QStringLiteral("ndt7-client.exe"));
    QVERIFY(media::stageMediaProgram(helper("BIGLYBTC_TEST_NDT7_SUCCESS"), executable));
    const auto path = QDir::toNativeSeparators(executable).toStdWString();
    const auto handle = ::CreateFileW(path.c_str(), FILE_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const auto error = handle == INVALID_HANDLE_VALUE ? ::GetLastError() : ERROR_SUCCESS;
    QVERIFY2(handle != INVALID_HANDLE_VALUE,
        qPrintable(QStringLiteral("Cannot acquire FILE_EXECUTE on the staged helper (Windows error %1)").arg(error)));
    QVERIFY(::CloseHandle(handle));
  }
#endif

  void openingRequiresSeparateStartAction() {
    const auto executable = qgetenv("BIGLYBTC_TEST_NDT7_SUCCESS");
    QFile helper(QString::fromUtf8(executable));
    QVERIFY(helper.open(QIODevice::ReadOnly));
    const auto digest = QCryptographicHash::hash(helper.readAll(),QCryptographicHash::Sha256).toHex();
    qputenv("BIGLYBTC_NDT7_CLIENT",executable);
    qputenv("BIGLYBTC_NDT7_SHA256",digest);

    QMainWindow parent;
    auto* tools=parent.menuBar()->addMenu(QStringLiteral("Tools"));
    tools->setObjectName(QStringLiteral("classic-tools-menu"));
    biglybtc::app::bindNetworkMeasurementControl(parent);
    auto* speed=tools->findChild<QAction*>(QStringLiteral("network-speed-test-action"));
    QVERIFY(speed);
    speed->trigger();
    auto* dialog=parent.findChild<QDialog*>(QStringLiteral("network-speed-test"));
    QVERIFY(dialog);
    auto* test=dialog->findChild<biglybtc::app::Ndt7Measurement*>();
    auto* start=dialog->findChild<QPushButton*>(QStringLiteral("network-speed-test-start"));
    QVERIFY(test&&start&&start->isEnabled());
    QSignalSpy done(test,&biglybtc::app::Ndt7Measurement::measured);
    QSignalSpy stopped(test,&biglybtc::app::Ndt7Measurement::stopped);
    QTest::qWait(100);
    QVERIFY(done.empty()&&stopped.empty()&&start->isEnabled());
    start->click();
    QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,5000);
    QVERIFY(stopped.empty());
    QVERIFY(start->isEnabled());
    dialog->close();
    QTRY_VERIFY(parent.findChild<QDialog*>(QStringLiteral("network-speed-test"))==nullptr);
  }

  void verifiedHelperReturnsOnlyThroughputs() {
    qputenv("BIGLYBTC_TEST_DENIED_CHILD_ENV","generated");
    app::Ndt7Measurement measurement;
    QSignalSpy done(&measurement,&app::Ndt7Measurement::measured);
    QSignalSpy stopped(&measurement,&app::Ndt7Measurement::stopped);
    auto program=helper("BIGLYBTC_TEST_NDT7_SUCCESS");
    const auto digest=program.sha256;
    program.sha256.fill('\0');
    QVERIFY(!measurement.start(program));
    program.sha256=digest;
    QVERIFY(measurement.start(program));
    QVERIFY(!measurement.start(program));
    QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,5000);
    QVERIFY(stopped.empty());
    QCOMPARE(done.front().at(0).toDouble(),123.5);
    QCOMPARE(done.front().at(1).toDouble(),12.25);
  }

  void cancellationJoinsBeforeAnotherRun() {
    app::Ndt7Measurement measurement;
    QSignalSpy done(&measurement,&app::Ndt7Measurement::measured);
    QSignalSpy stopped(&measurement,&app::Ndt7Measurement::stopped);
    QVERIFY(measurement.start(helper("BIGLYBTC_TEST_NDT7_SLOW")));
    measurement.cancel();
    QTRY_COMPARE_WITH_TIMEOUT(stopped.size(),1,5000);
    QCOMPARE(stopped.front().front().toString(),QStringLiteral("Network speed test cancelled."));
    QVERIFY(done.empty());
    QVERIFY(measurement.start(helper("BIGLYBTC_TEST_NDT7_SUCCESS")));
    QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,5000);
  }

  void onlyCompleteSuccessfulMeasurementsProduceResults_data() {
    QTest::addColumn<QByteArray>("fixture");
    QTest::addColumn<bool>("success");
    QTest::newRow("measured-zero") << QByteArray("BIGLYBTC_TEST_NDT7_ZERO") << true;
    QTest::newRow("missing-data") << QByteArray("BIGLYBTC_TEST_NDT7_INCOMPLETE") << false;
    QTest::newRow("helper-error-with-an-output-summary") << QByteArray("BIGLYBTC_TEST_NDT7_ERROR") << false;
    QTest::newRow("nonzero-exit-with-a-valid-summary") << QByteArray("BIGLYBTC_TEST_NDT7_NONZERO") << false;
  }

  void onlyCompleteSuccessfulMeasurementsProduceResults() {
    QFETCH(QByteArray, fixture);
    QFETCH(bool, success);
    app::Ndt7Measurement measurement;
    QSignalSpy done(&measurement,&app::Ndt7Measurement::measured);
    QSignalSpy stopped(&measurement,&app::Ndt7Measurement::stopped);
    QVERIFY(measurement.start(helper(fixture.constData())));
    if (success) {
      QTRY_COMPARE_WITH_TIMEOUT(done.size(),1,5000);
      QCOMPARE(done.front().at(0).toDouble(),0.0);
      QCOMPARE(done.front().at(1).toDouble(),12.25);
      QVERIFY(stopped.empty());
    } else {
      QTRY_COMPARE_WITH_TIMEOUT(stopped.size(),1,5000);
      QVERIFY(done.empty());
      QCOMPARE(stopped.front().front().toString(),
          QStringLiteral("The measurement client did not return a complete network speed test."));
    }
  }

  void oversizedOutputFailsWithoutAResult() {
    app::Ndt7Measurement measurement;
    QSignalSpy done(&measurement,&app::Ndt7Measurement::measured);
    QSignalSpy stopped(&measurement,&app::Ndt7Measurement::stopped);
    QVERIFY(measurement.start(helper("BIGLYBTC_TEST_NDT7_OVERSIZE")));
    QTRY_COMPARE_WITH_TIMEOUT(stopped.size(),1,5000);
    QCOMPARE(stopped.front().front().toString(),QStringLiteral("The measurement client exceeded its output limit."));
    QVERIFY(done.empty());
  }
};

QTEST_MAIN(Ndt7Tests)
#include "ndt7_measurement_tests.moc"
