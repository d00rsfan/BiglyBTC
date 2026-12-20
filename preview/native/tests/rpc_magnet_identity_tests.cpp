// SPDX-License-Identifier: GPL-2.0-or-later
#include "rpc_identity_store.hpp"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <filesystem>
#include <iostream>
#include <stdexcept>

using namespace biglybtc;
namespace {
void check(bool ok, const char* message) {
  if (!ok) { throw std::runtime_error(message); }
}
void write(const QString& path, const QByteArray& bytes) {
  QFile file(path);
  check(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush(), "write fixture");
}
QByteArray read(const QString& path) {
  QFile file(path);
  check(file.open(QIODevice::ReadOnly), "read fixture");
  return file.readAll();
}
}

int main() try {
  QTemporaryDir profile;
  check(profile.isValid(), "temporary profile");
  const auto settings = profile.filePath("biglybt.config");
  const auto inventory = profile.filePath("downloads.config");
  const auto archive = profile.filePath("dlarchive.config");
  const QByteArray empty = "d9:downloadslee";
  const QByteArray archived = "d5:stubsld4:attrd25:Plugin.xmwebui.xmui.dl.idi41ee4:hash20:aaaaaaaaaaaaaaaaaaaaeee";
  write(inventory, empty);
  write(archive, archived);
  write(settings, "d4:keepi7ee");
  const auto path = std::filesystem::path(profile.path().toStdU16String());
  const auto hash = core::TorrentHash::parse(std::string(20, 'm'));
  const auto existing = core::TorrentHash::parse(std::string(20, 'a'));
  check(hash && existing, "fixture hashes");
  {
    auto lease = storage::ProfileLease::acquire(path);
    check(lease.has_value(), "acquire");
    const auto id = storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *hash, 0);
    if (!id) { throw std::runtime_error(id.error().message); }
    check(*id == 42 && read(settings).contains("4:keepi7e"), "advance past archive");
    const auto before = read(settings);
    check(!storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *existing, 42), "archived hash");
    check(!storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *hash, 43), "counter rollback");
    const auto full = core::TorrentHash::parse(std::string(32, 'a'));
    check(full && !storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *full, 42), "full v2 alias");
    check(!storage::reserveMagnetRpcIdentity(*lease, "xmwebui", {}, 42), "invalid empty hash");
    for (const auto& file : {inventory, archive}) {
      const auto staging = file + ".saving";
      write(staging, read(file));
      check(!storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *hash, 42), "staged inventory");
      check(read(staging) == read(file) && QFile::remove(staging), "unchanged staging");
    }
    check(read(settings) == before, "no rejected writes");
  }
  {
    auto lease = storage::ProfileLease::acquire(path);
    check(lease.has_value(), "reopen");
    const auto id = storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *hash, 0);
    check(id && *id == 43, "never reuse temporary ID");
    const auto snapshot = storage::readRpcProfileSnapshot(*lease, "xmwebui");
    check(snapshot && snapshot->nextId == 44 && snapshot->identities.size() == 1, "counter only");
  }
  check(read(inventory) == empty && read(archive) == archived, "unchanged membership");
  check(QDir(profile.path()).mkdir("active"), "create active state");
  const auto active = core::TorrentHash::parse(std::string(20, 'b'));
  check(active.has_value(), "active hash");
  const auto state = profile.filePath("active/" + QString::fromStdString(active->hex()) + ".dat");
  const QByteArray saved = "d9:downloadsld8:save_dir4:/tmp5:statei70e7:torrent6:unused12:torrent_hash20:bbbbbbbbbbbbbbbbbbbbeee";
  const QByteArray attributes = "d10:attributesd25:Plugin.xmwebui.xmui.dl.idi73ee4:infod4:name9:generatedee";
  write(inventory, saved);
  write(state, attributes);
  {
    auto lease = storage::ProfileLease::acquire(path);
    check(lease && !storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *active, 43), "active hash");
    const auto id = storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *hash, 43);
    check(id && *id == 74, "advance past active IDs");
    const auto before = read(settings);
    check(storage::checkMagnetRpcCompletion(*lease, "xmwebui", *hash, 74).has_value(), "preflight valid completion");
    check(!storage::checkMagnetRpcCompletion(*lease, "xmwebui", *hash, 73), "preflight ID collision");
    check(read(settings) == before, "preflight leaves the counter unchanged");
    check(read(state) == attributes && read(inventory) == saved, "unchanged active attributes");
  }
  write(state, QByteArray(attributes).replace("i73e", "i41e"));
  {
    auto lease = storage::ProfileLease::acquire(path);
    const auto before = read(settings);
    check(lease && !storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *hash, 74), "duplicate IDs");
    check(!storage::checkMagnetRpcCompletion(*lease, "xmwebui", *hash, 74), "preflight duplicate IDs");
    check(read(settings) == before, "preserve duplicate inventory counter");
  }
  write(state, attributes);
  // Simulate the completed torrent being published stopped with no RPC ID.
  const auto completed = profile.filePath("active/" + QString::fromStdString(hash->hex()) + ".dat");
  write(completed, "d10:attributesde4:infod4:name9:generatedee");
  write(inventory, QByteArray(saved).replace(QByteArray(20, 'b'), QByteArray(20, 'm')));
  {
    auto lease = storage::ProfileLease::acquire(path);
    check(lease.has_value(), "reopen after metadata");
    check(!storage::allocateWaitingMagnetRpcIdentity(*lease, "xmwebui", *hash, 74), "reject stopped import");
    const auto id = storage::allocateRpcIdentity(*lease, "xmwebui", *hash, storage::RpcIdentityMember::Stopped);
    if (!id) { throw std::runtime_error(id.error().message); }
    check(*id == 75, "completed download gets its own ID");
    const auto snapshot = storage::readRpcProfileSnapshot(*lease, "xmwebui");
    check(snapshot && snapshot->nextId == 76 && snapshot->identities.size() == 2 &&
        snapshot->identities.front().id == 75, "persist completed download ID");
  }
  const auto waiting = QByteArray(saved).replace(QByteArray(20, 'b'), QByteArray(20, 'm')).replace("i70e", "i0e");
  write(inventory, waiting);
  write(completed, "d10:attributesde4:infod4:name9:generatedee");
  {
    auto lease = storage::ProfileLease::acquire(path);
    check(lease.has_value(), "reopen waiting magnet");
    const auto before = read(settings);
    check(!storage::allocateRpcIdentity(*lease, "xmwebui", *hash, storage::RpcIdentityMember::Stopped),
        "ordinary allocation rejects waiting rows");
    for (const auto pending : {0, 41, 76}) {
      check(!storage::allocateWaitingMagnetRpcIdentity(*lease, "xmwebui", *hash, pending), "invalid pending ID");
    }
    check(read(settings) == before, "rejected completion preserves sequence");
    const auto id = storage::allocateWaitingMagnetRpcIdentity(*lease, "xmwebui", *hash, 74);
    check(id && *id == 76, "waiting magnet gets its own ID");
    const auto after = read(settings);
    const auto retry = storage::allocateWaitingMagnetRpcIdentity(*lease, "xmwebui", *hash, 74);
    check(retry && *retry == *id && read(settings) == after && read(inventory) == waiting, "repeat waiting completion");
  }
  write(inventory, saved);
  for (const auto* value : {"i9223372036854775806e", "i9223372036854775807e", "3:bad", "i0e"}) {
    const auto original = QByteArray("d27:Plugin.xmwebui.xmui.next.id") + value + "e";
    write(settings, original);
    auto lease = storage::ProfileLease::acquire(path);
    check(lease && !storage::reserveMagnetRpcIdentity(*lease, "xmwebui", *hash, 0), "reject unusable counter");
    check(read(settings) == original, "preserve unusable counter");
  }
  const std::string latin = "caf\xc3\xa9";
  const std::string unsupported = "\xd7\x93\xd7\x9c\xd7\xaa";
  const QByteArray encoded = "d24:Plugin.caf\xe9.xmui.next.idi90ee";
  write(settings, encoded);
  {
    auto lease = storage::ProfileLease::acquire(path);
    check(lease && !storage::reserveMagnetRpcIdentity(*lease, unsupported, *hash, 0), "unrepresentable key");
    check(read(settings) == encoded, "no unreadable key");
    const auto id = storage::reserveMagnetRpcIdentity(*lease, latin, *hash, 0);
    check(id && *id == 90 && read(settings) == QByteArray(encoded).replace("i90e", "i91e"), "Latin-1 reservation");
  }
  write(inventory, QByteArray(saved).replace(QByteArray(20, 'b'), QByteArray(20, 'm')));
  write(completed, "d10:attributesde4:infod4:name9:generatedee");
  {
    auto lease = storage::ProfileLease::acquire(path);
    check(lease && !storage::allocateRpcIdentity(*lease, unsupported, *hash, storage::RpcIdentityMember::Stopped),
        "unrepresentable completed key");
    const auto id = storage::allocateRpcIdentity(*lease, latin, *hash, storage::RpcIdentityMember::Stopped);
    check(id && *id == 91 && read(settings) == QByteArray(encoded).replace("i90e", "i92e"), "Latin-1 completion");
  }
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
