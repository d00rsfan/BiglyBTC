// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "media_program.hpp"

#include <QProcess>
#include <QTimer>

#include <memory>

class QTemporaryDir;

namespace biglybtc::app {

class Ndt7Measurement final : public QObject {
  Q_OBJECT
public:
  explicit Ndt7Measurement(QObject* parent = nullptr);
  ~Ndt7Measurement() override;

  // The caller obtains consent from the user before starting each measurement.
  bool start(const media::MediaProgram& program);
  void cancel();

signals:
  void measured(double downloadMbps, double uploadMbps);
  void stopped(const QString& message);

private:
  void receiveOutput();
  void finish(bool successful);

  std::unique_ptr<QTemporaryDir> work_;
  QProcess process_;
  QTimer deadline_;
  QByteArray output_;
  QString failure_;
};

} // namespace biglybtc::app
