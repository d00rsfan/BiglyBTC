// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "library_model.hpp"
#include "local_rpc_lifecycle.hpp"
#include "local_session.hpp"
#include "managed_download.hpp"
#include "managed_file_details.hpp"
#include "peer_snapshot.hpp"
#include "profile.hpp"
#include "rpc_http.hpp"
#include "rpc_identity_store.hpp"
#include "biglybtc/saved_download_tag_edits.hpp"

#include <QEventLoop>
#include <QSet>
#include <array>
#include <memory>
#include <span>

namespace biglybtc::pairing { class LocalTunnel; }
namespace biglybtc::search { struct SavedSubscriptionSelector; struct SubscriptionResultEdit; }

namespace biglybtc::app {

inline constexpr std::size_t MaximumRpcLocalErrorBytes = 32768;
QString localRpcResultAge(qint64 elapsedMillis);
QString localRpcResultSize(QStringView formatted);

struct RpcTorrentAddRequest {
  QByteArray metainfo;
  QString magnet, friendlyName;
  QString directory;
  std::optional<std::string> category;
  QStringList tags;
  std::vector<std::size_t> wanted, unwanted, high, low;
  bool stopped = false, sequential = false, pauseAfterImport = false;
};

struct RpcTorrentAddReceipt {
  QString hash, name;
  std::optional<qint64> id;
  bool duplicate = false;
  QString warning;
};

class LocalRpcService final {
  friend class SessionBridge;
  struct PendingMagnet {
    RpcTorrentAddReceipt receipt;
    std::string source;
    qint64 added = 0;
  };
  const auto& pendingMagnet() const noexcept { return pendingMagnet_; }
  void forgetPendingMagnet() noexcept {
    if (pendingMagnet_) {
      noteRemovedTorrent(*pendingMagnet_->receipt.id);
      pendingMagnet_.reset();
      revision_ = 0;
    }
  }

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
  using ControlDownloads = std::function<std::expected<void, storage::Error>(
      ui::DownloadTargets, core::DownloadAction, bool all)>;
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
  using SubscriptionEdits = std::function<std::expected<void, storage::Error>(
      const search::SavedSubscriptionSelector&, std::span<const search::SubscriptionResultEdit>)>;
  struct TagEdit {
    std::optional<qint32> id;
    std::optional<QString> name, group;
    std::optional<std::array<int, 3>> colour;
    std::optional<core::SavedTagConstraint> constraint;
    bool add = false, publicTag = false;
  };
  struct TagEditResult {
    qint32 id;
    bool canBePublic, publicTag, autoAdd, autoRemove;
  };
  using EditTag = std::function<std::expected<TagEditResult, storage::Error>(const TagEdit&)>;
  using Search = std::function<std::expected<QJsonObject, storage::Error>(const plugins::rpc::Call&)>;
  using AddTorrent = std::function<std::expected<RpcTorrentAddReceipt, storage::Error>(
      const RpcTorrentAddRequest&, const std::string&)>;
  using Lifecycle = LocalRpcLifecycle::Request;
  using ManualTagConfig = std::function<std::shared_ptr<const core::Document>()>;
  LocalRpcService(const storage::ProfileLease&, std::string originalPluginDirectory, Library, CurrentStatistics,
      CumulativeStatistics,
      AuthorizeWrite, TorrentMetadata, ManagedDownloads, PeerActivity, ControlDownloads, TorrentCommand, TorrentCommand,
      TorrentCommand, SetTorrentRates, AllocateIdentity, StoppedPublishedScrapeFailed = {}, TorrentPeers = {}, TorrentActivity = {},
      std::filesystem::path profile = {}, quint64 profileSession = 0, SubscriptionEdits = {}, EditTag = {},
      Search = {}, AddTorrent = {}, Lifecycle = {}, ManualTagConfig = {});
  ~LocalRpcService();
  bool start(quint16, plugins::rpc::HttpCredentials);
  void poll();
  void rejectLifecycleRequest() noexcept { lifecycle_.reject(); }
  std::optional<qint64> captureRemovedTorrentId(const core::TorrentHash&, std::stop_token) const noexcept;
  void noteRemovedTorrent(qint64 id) noexcept;
  quint16 port() const { return listener_.port(); }

private:
  plugins::rpc::DispatchResult dispatch(const plugins::rpc::Call&);
  plugins::rpc::DispatchResult sessionStatistics(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult sessionSettings(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult subscriptions(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult setSubscriptionResults(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult editTag(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult addTorrent(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult lifecycle(const plugins::rpc::Call&);
  plugins::rpc::DispatchResult configuration(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult writeConfiguration(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult writeSessionSettings(const plugins::rpc::Call&) const;
  plugins::rpc::DispatchResult pairingSettings(const plugins::rpc::Call&);
  plugins::rpc::PairedReply pairingRequest(QByteArrayView method, QByteArrayView target, QByteArrayView body);
  plugins::rpc::DispatchResult controlTorrents(const plugins::rpc::Call&, core::DownloadAction);
  plugins::rpc::DispatchResult applyTorrentCommand(const plugins::rpc::Call&,
      const TorrentCommand&, QString archivedFailure, qsizetype arguments = 1);
  plugins::rpc::DispatchResult setTorrentRateLimits(const plugins::rpc::Call&);
  std::optional<storage::ConfigFile> authorizedSettings() const;
  std::expected<void, storage::Error> refreshInventory(quint64 revision, bool force);

  const storage::ProfileLease& lease_;
  std::string originalPluginDirectory_;
  std::filesystem::path profile_;
  quint64 profileSession_;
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
  SubscriptionEdits subscriptionEdits_;
  EditTag editTag_;
  Search search_;
  AddTorrent addTorrent_;
  LocalRpcLifecycle lifecycle_;
  ManualTagConfig manualTagConfig_;
  QEventLoop loop_;
  std::unique_ptr<pairing::LocalTunnel> pairingTunnel_;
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
  std::optional<PendingMagnet> pendingMagnet_;
  qint64 lastMagnetId_ = 0;
};

} // namespace biglybtc::app
