// SPDX-License-Identifier: GPL-2.0-or-later
#include "media_program.hpp"

#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>

namespace biglybtc::media {

bool stageMediaProgram(const MediaProgram& program, const QString& destination) {
  constexpr qint64 maxExecutable = 64 * 1024 * 1024;
  const QFileInfo info(program.executable);
  if(!info.isAbsolute() || !info.isFile() || !info.isExecutable() || info.isSymLink() ||
      program.sha256.size() != 32 || info.size() <= 0 || info.size() > maxExecutable){
    return false;
  }
  QFile source(program.executable);
  QFile target(destination);
  auto permissions = QFileDevice::WriteOwner | QFileDevice::ReadOwner;
#ifdef Q_OS_WIN
  // Qt applies the NTFS ACL on creation. setPermissions() only changes the read-only attribute.
  permissions |= QFileDevice::ExeOwner;
#endif
  if(!source.open(QIODevice::ReadOnly) ||
      !target.open(QIODevice::WriteOnly | QIODevice::NewOnly, permissions)){
    return false;
  }
  // Verify the bytes copied into the private job directory, then execute
  // that same copy. A later replacement of the source pathname is irrelevant.
  QCryptographicHash hash(QCryptographicHash::Sha256);
  qint64 copied = 0;
  while(!source.atEnd()){
    const QByteArray chunk = source.read(64 * 1024);
    if(chunk.isEmpty() || chunk.size() > maxExecutable - copied || target.write(chunk) != chunk.size()){
      return false;
    }
    hash.addData(chunk);
    copied += chunk.size();
  }
  return copied > 0 && hash.result() == program.sha256 && target.flush() &&
      target.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner);
}

} // namespace biglybtc::media
