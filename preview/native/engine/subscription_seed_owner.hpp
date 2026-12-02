// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "dormant_seed_demand.hpp"
#include "subscription_seed_runtime.hpp"
#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/socket.hpp>

#include <memory>
#include <stop_token>

namespace libtorrent { struct session; struct read_piece_alert; }
namespace biglybtc::search { class DiscoveredSubscriptionPublication; }

namespace biglybtc::engine::detail {

class MetadataDiskPolicy;
class OriginalDiskFiles;

struct PreparedSubscriptionTorrent {
  libtorrent::add_torrent_params parameters;
  std::shared_ptr<OriginalDiskFiles> files;
};

// Prepare on the filesystem worker. The session must use the same disk policy.
std::optional<PreparedSubscriptionTorrent> prepareSubscriptionTorrent(
    const libtorrent::sha1_hash&,const SubscriptionSeedSource&,
    const std::filesystem::path& storageSlot,MetadataDiskPolicy&,
    std::function<bool()> sourceCurrent = {});

std::optional<PreparedSubscriptionTorrent> prepareSubscriptionUpgradeTorrent(
    const libtorrent::sha1_hash&,std::string_view validatedMetainfo,
    const std::filesystem::path& storageSlot,MetadataDiskPolicy&);

class SubscriptionSeedOwner {
public:
  static bool supported() noexcept;
  // Worker-only. The network extension records inbound demand without opening
  // files or adopting the first connection. A peer can retry after checking.
  void refresh(libtorrent::session&, MetadataDiskPolicy&, std::span<const SubscriptionSeedHash>,
      const SubscriptionSeedResolver&);
  void withdraw(libtorrent::session&, const libtorrent::info_hash_t&);
  void clear(libtorrent::session&);
  bool listening() const noexcept { return !candidates_.empty(); }
  std::span<const libtorrent::sha1_hash> candidates() const noexcept { return candidates_; }

private:
  using Clock = std::chrono::steady_clock;
  struct Active {
    libtorrent::torrent_handle handle;
    SubscriptionSeedSource source;
    Clock::time_point expires;
    Clock::time_point revalidateAt;
    bool ready = false;
  };
  std::shared_ptr<DormantSeedDemand> demand_;
  std::vector<libtorrent::sha1_hash> candidates_;
  std::map<libtorrent::sha1_hash, Active> active_;
  std::uint64_t nextStorageSlot_ = 0;
};

class PublicSubscriptionDownload {
public:
  using Clock=std::chrono::steady_clock;
  using Result=std::expected<std::string,storage::Error>;
  struct Peer { libtorrent::tcp::endpoint endpoint; bool crypto; };
  static constexpr std::size_t MaximumPeers=8;
  PublicSubscriptionDownload();
  ~PublicSubscriptionDownload();
  bool occupied() const noexcept { return bool(transfer_); }
  bool active() const noexcept;
  std::expected<void,storage::Error> start(libtorrent::session&,MetadataDiskPolicy&,const std::filesystem::path& slot,
      const search::DiscoveredSubscriptionPublication&,std::string metainfo,std::vector<Peer>,
      std::stop_token,Clock::time_point deadline);
  void advance(libtorrent::session&,MetadataDiskPolicy&);
  void readPiece(libtorrent::session&,MetadataDiskPolicy&,const libtorrent::read_piece_alert&);
  std::optional<Result> take();
  void cancel(libtorrent::session&,MetadataDiskPolicy&);
  void release(MetadataDiskPolicy&) noexcept; // After the SDK has joined.
private:
  struct Transfer;
  std::unique_ptr<Transfer> transfer_;
  void finish(libtorrent::session&,MetadataDiskPolicy&,Result);
};

} // namespace biglybtc::engine::detail
