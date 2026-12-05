// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QString>

namespace biglybtc::media {

struct MediaProgram {
  QString executable;
  QByteArray sha256;
};

// Stage and authenticate the exact private copy that will run.
bool stageMediaProgram(const MediaProgram&, const QString& destination);

} // namespace biglybtc::media
