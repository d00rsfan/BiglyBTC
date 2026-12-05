// SPDX-License-Identifier: GPL-2.0-or-later
#include "ndt7_measurement.hpp"

#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <cmath>
#include <optional>
#include <utility>

namespace biglybtc::app {
namespace {
constexpr qsizetype OutputLimit = 16 * 1024;

std::optional<double> throughput(const QJsonObject& summary, const QString& direction) {
  const auto sample = summary.value(direction).toObject().value(QStringLiteral("Throughput")).toObject();
  const auto value = sample.value(QStringLiteral("Value")).toDouble(-1);
  if (sample.value(QStringLiteral("Unit")) != QStringLiteral("Mbit/s") || value < 0 || !std::isfinite(value)) {
    return {};
  }
  return value;
}

QProcessEnvironment measurementEnvironment() {
  QProcessEnvironment environment;
#ifdef _WIN32
  // Go uses the OS trust store. Preserve only the Windows system directory.
  const auto system = QProcessEnvironment::systemEnvironment();
  const QString systemRoot = QStringLiteral("SystemRoot");
  const auto windowsDirectory = system.value(systemRoot);
  if (!windowsDirectory.isEmpty()) { environment.insert(systemRoot, windowsDirectory); }
  environment.insert(QStringLiteral("PATH"), windowsDirectory.isEmpty()
      ? QString{} : QDir(windowsDirectory).filePath(QStringLiteral("System32")));
#endif
  // The upstream client also obtains command options from its environment.
  return environment;
}
} // namespace

Ndt7Measurement::Ndt7Measurement(QObject* parent) : QObject(parent) {
  deadline_.setSingleShot(true);
  connect(&deadline_, &QTimer::timeout, this, [this] {
    if (failure_.isEmpty()) { failure_ = tr("The network speed test timed out."); }
    process_.kill();
  });
  connect(&process_, &QProcess::readyReadStandardOutput, this, &Ndt7Measurement::receiveOutput);
  connect(&process_, &QProcess::started, this, [this] {
    if (!failure_.isEmpty()) { process_.kill(); }
  });
  connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart) {
      qWarning("Could not launch the network speed test helper: %s", qPrintable(process_.errorString()));
      finish(false);
    }
  });
  connect(&process_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
    finish(code == 0 && status == QProcess::NormalExit);
  });
}

Ndt7Measurement::~Ndt7Measurement() {
  process_.disconnect(this);
  if (process_.state() != QProcess::NotRunning) {
    process_.kill();
    process_.waitForFinished(2000);
  }
}

bool Ndt7Measurement::start(const media::MediaProgram& program) {
  if (work_ || process_.state() != QProcess::NotRunning) { return false; }
  auto directory = std::make_unique<QTemporaryDir>(QDir::tempPath() + QStringLiteral("/biglybtc-ndt7-XXXXXX"));
  if (!directory->isValid()) { return false; }
#ifdef _WIN32
  const auto executable = directory->filePath(QStringLiteral("ndt7-client.exe"));
#else
  const auto executable = directory->filePath(QStringLiteral("ndt7-client"));
#endif
  if (!media::stageMediaProgram(program, executable)) { return false; }
  work_ = std::move(directory);
  output_.clear();
  failure_.clear();
  process_.setProgram(executable);
  process_.setArguments({QStringLiteral("-format=json"), QStringLiteral("-quiet=true"),
      QStringLiteral("-scheme=wss"), QStringLiteral("-timeout=55s"), QStringLiteral("-client-name=BiglyBTC")});
  process_.setWorkingDirectory(work_->path());
  process_.setProcessEnvironment(measurementEnvironment());
  process_.setStandardInputFile(QProcess::nullDevice());
  process_.setStandardErrorFile(QProcess::nullDevice());
  deadline_.start(60000);
  process_.start(QIODevice::ReadOnly);
  return true;
}

void Ndt7Measurement::cancel() {
  if (!work_) { return; }
  if (failure_.isEmpty()) { failure_ = tr("Network speed test cancelled."); }
  process_.kill();
}

void Ndt7Measurement::receiveOutput() {
  const auto chunk = process_.readAllStandardOutput();
  if (chunk.size() > OutputLimit - output_.size()) {
    if (failure_.isEmpty()) { failure_ = tr("The measurement client exceeded its output limit."); }
    process_.kill();
    return;
  }
  if (failure_.isEmpty()) { output_ += chunk; }
}

void Ndt7Measurement::finish(bool successful) {
  if (!work_) { return; }
  deadline_.stop();
  receiveOutput();
  auto failure = std::exchange(failure_, {});
  const auto report = std::exchange(output_, {});
  work_.reset();
  if (successful && failure.isEmpty()) {
    const auto summary = QJsonDocument::fromJson(report).object();
    const auto download = throughput(summary, QStringLiteral("Download"));
    const auto upload = throughput(summary, QStringLiteral("Upload"));
    if (download && upload) {
      emit measured(*download, *upload);
      return;
    }
  }
  if (failure.isEmpty()) { failure = tr("The measurement client did not return a complete network speed test."); }
  emit stopped(failure);
}

} // namespace biglybtc::app
