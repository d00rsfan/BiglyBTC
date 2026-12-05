// SPDX-License-Identifier: GPL-2.0-or-later
#include "ndt7_controls.hpp"
#include "ndt7_measurement.hpp"

#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QLabel>
#include <QLocale>
#include <QMainWindow>
#include <QMenu>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>

namespace biglybtc::app {
namespace {
constexpr auto DialogName = "network-speed-test";

media::MediaProgram configuredClient() {
  const auto digest = qgetenv("BIGLYBTC_NDT7_SHA256");
  const auto hex = [](char value) {
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f') || (value >= 'A' && value <= 'F');
  };
  if (digest.size() != 64 || !std::ranges::all_of(digest, hex)) { return {}; }
  return {qEnvironmentVariable("BIGLYBTC_NDT7_CLIENT"), QByteArray::fromHex(digest)};
}

void openNetworkMeasurement(QMainWindow& window) {
  if (auto* current = window.findChild<QDialog*>(QString::fromLatin1(DialogName))) {
    current->raise();
    current->activateWindow();
    return;
  }

  const auto program = configuredClient();
  const QFileInfo executable(program.executable);
  const bool available = executable.isAbsolute() && executable.isFile() && executable.isExecutable() && !executable.isSymLink();
  auto* dialog = new QDialog(&window);
  dialog->setObjectName(QString::fromLatin1(DialogName));
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setWindowTitle(QObject::tr("Network Speed Test"));

  auto* layout = new QVBoxLayout(dialog);
  auto* privacy = new QLabel(QObject::tr(
      "This test uses a direct Internet connection. M-Lab publishes your public IP address, test time, "
      "and results. <a href=\"https://www.measurementlab.net/privacy/\">M-Lab privacy policy</a>."), dialog);
  privacy->setTextFormat(Qt::RichText);
  privacy->setOpenExternalLinks(true);
  privacy->setWordWrap(true);
  layout->addWidget(privacy);

  auto* status = new QLabel(dialog);
  status->setObjectName(QStringLiteral("network-speed-test-status"));
  status->setWordWrap(true);
  if (!available) {
    status->setText(QObject::tr("Configure M-Lab ndt7-client v0.10.1 to enable this test. "
        "Set BIGLYBTC_NDT7_CLIENT to the absolute executable path and BIGLYBTC_NDT7_SHA256 to its SHA-256."));
  }
  layout->addWidget(status);

  auto* commands = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
  auto* start = commands->addButton(QObject::tr("Start test"), QDialogButtonBox::ActionRole);
  auto* close = commands->button(QDialogButtonBox::Close);
  start->setObjectName(QStringLiteral("network-speed-test-start"));
  status->setVisible(!available);
  start->setEnabled(available);
  // Keep Enter from starting a measurement as soon as the dialog opens.
  start->setAutoDefault(false);
  close->setDefault(true);
  layout->addWidget(commands);

  auto* measurement = new Ndt7Measurement(dialog);
  const auto display = [status, start, close](const QString& message) {
    status->setText(message);
    status->show();
    start->setEnabled(true);
    close->setText(QObject::tr("Close"));
  };

  QObject::connect(start, &QPushButton::clicked, dialog, [=] {
    start->setEnabled(false);
    close->setText(QObject::tr("Cancel test"));
    status->setText(QObject::tr("Measuring download and upload speed…"));
    status->show();
    if (!measurement->start(program)) { display(QObject::tr("Could not start the verified M-Lab test client.")); }
  });
  QObject::connect(close, &QPushButton::clicked, dialog, [=] {
    if (available && !start->isEnabled()) { measurement->cancel(); }
    else { dialog->close(); }
  });
  QObject::connect(measurement, &Ndt7Measurement::stopped, dialog, display);
  QObject::connect(measurement, &Ndt7Measurement::measured, dialog, [display](double download, double upload) {
    const QLocale locale;
    display(QObject::tr("Download %1 Mbit/s\nUpload %2 Mbit/s")
        .arg(locale.toString(download,'f',2), locale.toString(upload,'f',2)));
  });
  dialog->resize(400, dialog->sizeHint().height());
  dialog->open();
}
} // namespace

void bindNetworkMeasurementControl(QMainWindow& window) {
  auto* tools = window.findChild<QMenu*>(QStringLiteral("classic-tools-menu"));
  if (!tools) { return; }
  auto* action = tools->addAction(QObject::tr("Network Speed Test…"));
  action->setObjectName(QStringLiteral("network-speed-test-action"));
  QObject::connect(action, &QAction::triggered, &window, [&window] { openNetworkMeasurement(window); });
}

} // namespace biglybtc::app
