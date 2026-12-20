// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "library_model.hpp"
#include "local_rpc_lifecycle.hpp"
#include "local_session.hpp"
#include "profile.hpp"
#include "rpc_http.hpp"

#include <QEventLoop>
#include <QSet>

namespace biglybtc::app {

class LocalSimpleApi final {
public:
  using Library = std::function<ui::Presentation()>;
  using TorrentFiles = std::function<std::expected<engine::TorrentDetails, storage::Error>(const core::TorrentHash&)>;
  using EditTag = std::function<std::expected<void, storage::Error>(
      const core::TorrentHash&, const QString&, bool add)>;
  using SetCategory = std::function<std::expected<void, storage::Error>(
      const core::TorrentHash&, const std::optional<std::string>&)>;
  using MarkResultsRead = std::function<std::expected<void, storage::Error>(QStringView, const QSet<QString>&)>;
  static std::expected<void, storage::Error> checkSettings(const storage::ProfileLease&);
  LocalSimpleApi(const storage::ProfileLease&, Library, TorrentFiles, EditTag, SetCategory, MarkResultsRead, LocalRpcLifecycle::Request);
  std::expected<quint16, storage::Error> start();
  void poll();
  void rejectLifecycleRequest() noexcept { lifecycle_.reject(); }
private:
  plugins::rpc::LocalGetReply get(QByteArrayView);
  plugins::rpc::LocalGetReply listDownloads() const;
  plugins::rpc::LocalGetReply listArchive() const;
  plugins::rpc::LocalGetReply listHistory() const;
  plugins::rpc::LocalGetReply listFiles(QByteArray hash) const;
  const storage::ProfileLease& lease_;
  Library library_;
  TorrentFiles torrentFiles_;
  EditTag editTag_;
  SetCategory setCategory_;
  MarkResultsRead markResultsRead_;
  LocalRpcLifecycle lifecycle_;
  QEventLoop loop_;
  plugins::rpc::LocalRpcHttpServer listener_;
};

} // namespace biglybtc::app
