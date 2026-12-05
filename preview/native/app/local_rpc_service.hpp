// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "library_model.hpp"
#include "local_session.hpp"
#include "managed_download.hpp"
#include "managed_file_details.hpp"
#include "peer_snapshot.hpp"
#include "profile.hpp"
#include "rpc_http.hpp"
#include "rpc_identity_store.hpp"

#include <QEventLoop>
#include <QSet>
#include <array>
#include <memory>

namespace biglybtc::app {

inline constexpr std::size_t MaximumRpcLocalErrorBytes = 32768;

class LocalRpcService final {
public:
  using Library = std::function<ui::Presentation()>;
  struct TransferStatistics {
    qint64 downloadedBytes;
    qint64 uploadedBytes;
    qint64 secondsActive;
  };
  struct CumulativeTransferStatistics {
    TransferStatistics totals;
    std::optional<qint64> filesAdded;
  };
  using CurrentStatistics = std::function<std::optional<TransferStatistics>()>;
  using CumulativeStatistics = std::function<std::optional<CumulativeTransferStatistics>()>;
  using AuthorizeWrite = std::function<bool(const storage::ConfigFile&)>;
  using TorrentCommand = std::function<std::expected<void, storage::Error>(ui::DownloadTargets)>;
  using RateChanges = std::array<std::optional<int>, 2>;
  using SetTorrentRates = std::function<std::expected<void, storage::Error>(ui::DownloadTargets, const RateChanges&)>;
  using ControlDownloads = std::function<std::expected<void, storage::Error>(ui::DownloadTargets, core::DownloadAction)>;
  using AllocateIdentity = std::function<std::expected<qint64, storage::Error>(
      ui::Target, const std::string&, storage::RpcIdentityMember)>;
  using TorrentMetadata = std::function<std::optional<engine::CurrentTorrentDetails>(
      const core::TorrentHash&, engine::CurrentTorrentFileQuery)>;
  using ManagedDownloads = std::function<std::vector<engine::ManagedDownloadStatus>(bool sampleEta)>;
  using PeerActivity = std::function<std::optional<engine::PeerTransferActivity>(
      const core::TorrentHash&, std::uint64_t admission, std::size_t& remainingConnections)>;
  struct PeerConnection {
    engine::LivePeer peer;
    QString countryCode;
  };
  using TorrentPeers = std::function<std::optional<std::vector<PeerConnection>>(
      const core::TorrentHash&, std::uint64_t admission, std::size_t maximum, std::size_t& remainingVisits, bool includeCountry)>;

  using StoppedPublishedScrapeFailed = std::function<std::optional<bool>(const core::TorrentHash&)>;
  using TorrentActivity = std::function<std::optional<engine::RpcPayloadActivity>(const core::TorrentHash&, std::uint64_t)>;
  LocalRpcService(const storage::ProfileLease&, std::string originalPluginDirectory, Library, CurrentStatistics,
      CumulativeStatistics,
      AuthorizeWrite, TorrentMetadata, ManagedDownloads, PeerActivity, ControlDownloads, TorrentCommand, TorrentCommand,
      TorrentCommand, SetTorrentRates, AllocateIdentity, StoppedPublishedScrapeFailed = {}, TorrentPeers = {}, TorrentActivity = {});
  bool start(quint16, plugins::rpc::HttpCredentials);
  void poll();
  std::optional<qint64> captureRemovedTorrentId(const core::TorrentHash&, std::stop_token) const noexcept;
  void noteRemovedTorrent(qint64 id) noexcept;
  quint16 port() const { return listener_.port(); }

private:
  plugins::rpc::DispatchResult dispatch(const plugins::rpc::Call&);
  plugins::rpc::DispatchResult sessionStatistics(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult sessionSettings(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult writeSessionSettings(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult controlTorrents(const plugins::rpc::Call&, core::DownloadAction);
  plugins::rpc::DispatchResult applyTorrentCommand(const plugins::rpc::Call&,
      const TorrentCommand&, QString archivedFailure, qsizetype arguments = 1);
  plugins::rpc::DispatchResult setTorrentRateLimits(const plugins::rpc::Call&);
  std::optional<storage::ConfigFile> authorizedSettings() const;
  std::expected<void, storage::Error> refreshInventory(quint64 revision, bool force);

  const storage::ProfileLease& lease_;
  std::string originalPluginDirectory_;
  Library library_;
  CurrentStatistics currentStatistics_;
  CumulativeStatistics cumulativeStatistics_;
  AuthorizeWrite authorizeWrite_;
  TorrentMetadata metadata_;
  ManagedDownloads managedDownloads_;
  PeerActivity peerActivity_;
  ControlDownloads controlDownloads_;
  TorrentCommand recheckDownloads_;
  TorrentCommand removeDownloads_;
  TorrentCommand reannounceDownloads_;
  SetTorrentRates setTorrentRates_;
  AllocateIdentity allocateIdentity_;
  StoppedPublishedScrapeFailed stoppedPublishedScrapeFailed_;
  TorrentPeers torrentPeers_;
  TorrentActivity torrentActivity_;
  QEventLoop loop_;
  plugins::rpc::LocalRpcHttpServer listener_;
  quint64 revision_ = 0;
  QMap<QString, qint64> persistedIds_;
  QSet<QString> hiddenLowNoise_;
  QSet<QString> hiddenInventory_;
  QSet<QString> metadataDownloads_;
  QMap<QString, bool> persistedForce_;
  QMap<QString, qint64> persistedAdded_;
  QMap<QString, qint64> persistedInactiveActivity_;
  QMap<qint64, QJsonObject> recentRows_;
  std::weak_ptr<void> pendingRecentReply_;
  struct PendingRemoval {
    qint64 id = 0;
    quint64 sequence = 0;
  };
  std::array<PendingRemoval, 256> pendingRemovals_{};
  std::size_t pendingRemovalCount_ = 0;
  quint64 removalSequence_ = 0;
  std::vector<storage::PersistedRpcIdentity> archived_;
};

} // namespace biglybtc::app
