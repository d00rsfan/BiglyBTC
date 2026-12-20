// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_program.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <windows.h>

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);
  QTemporaryDir directory;
  QFile source(QCoreApplication::applicationFilePath());
  if (!directory.isValid() || !source.open(QIODevice::ReadOnly)) {
    qCritical("Cannot prepare the media program fixture");
    return 1;
  }
  // Stage a copy of this executable locally. No external helper is needed.
  const auto digest = QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256);
  source.close();
  const auto target = directory.filePath(QStringLiteral("media-helper.exe"));
  if (!biglybtc::media::stageMediaProgram({source.fileName(), digest}, target)) {
    qCritical("Could not stage the media program");
    return 2;
  }
  const auto path = QDir::toNativeSeparators(target).toStdWString();
  const auto handle = ::CreateFileW(path.c_str(), FILE_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const auto error = ::GetLastError();
    qCritical("Cannot acquire FILE_EXECUTE on staged media program (Windows error %lu)", error);
    return 3;
  }
  return ::CloseHandle(handle) ? 0 : 4;
}
