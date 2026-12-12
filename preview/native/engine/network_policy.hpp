#pragma once

#include "biglybtc/bencode.hpp"
#include "biglybtc/auto_speed_v1.hpp"
#include "biglybtc/auto_speed_v2.hpp"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/settings_pack.hpp>

#include <expected>
#include <memory>
#include <string>
#include <vector>

namespace biglybtc::engine {

enum class NetworkMode { IsolatedLoopback, Normal };
// Existing saved Public routes may run while their saved overlay legs are inactive.
// This does not change default/new-intake policy or rewrite saved selections.
enum class NetworkPolicyContext { Standard, ExistingLibraryPublic };
enum class NetworkPolicyErrorCode { InvalidConfiguration, Unsupported, Limit, Memory, BindingUnavailable };
struct NetworkPolicyError {
  NetworkPolicyErrorCode code;
  // Configuration key / bounded field name only. Never contains credentials or URLs.
  std::string field;
};
enum class NetworkProxyKind { None, Socks4, Socks5, Http, Socks4a };
// Opaque proof owns the SAME already-loaded provider handle which passed the
// complete source/artifact/mapping guard. Call only on the owner worker; pure
// policy parsing never loads/verifies a provider. Missing/old SDK stays strict.
struct VerifiedSocks4Capability;
std::shared_ptr<const VerifiedSocks4Capability> verifiedSocks4Capability() noexcept;
// Additional same-image source marker required: old4a providers must not resolve webseed names locally.
bool verifiedSocks4WebSeeds(const std::shared_ptr<const VerifiedSocks4Capability>&) noexcept;
struct NetworkProxy {
  NetworkProxyKind kind = NetworkProxyKind::None;
  std::string host, username, password;
  int port = 0;
  bool peers = false, trackers = false, remoteDns = false;
};
struct NetworkPolicyOptions {
  // Public networking is an explicit caller choice, never inferred from config.
  NetworkMode mode = NetworkMode::IsolatedLoopback;
  // No equivalent original BEP14 setting; opt in explicitly.
  bool localDiscovery = false;
  // Requires both caller permission and original UPnP/NAT-PMP enable settings.
  bool portMapping = false;
  std::shared_ptr<const VerifiedSocks4Capability> socks4Capability{};
  // Original external-plugin directory basename, independent of runtime ID.
  std::string mldhtDirectory = "mldht";
  NetworkPolicyContext context = NetworkPolicyContext::Standard;
  bool autoSpeedAvailable = false;
};
struct NetworkPolicy {
  NetworkMode mode = NetworkMode::IsolatedLoopback;
  bool incomingTcp = true, outgoingTcp = true;
  bool incomingUtp = false, outgoingUtp = false;
  bool httpTrackers = false, udpTrackers = false;
  bool trackerPeers = true;
  bool pluginPeers = true;
  bool dht = false, pex = false, lsd = false, webSeeds = false;
  bool upnp = false, natpmp = false, ipv6 = false, requireEncryption = false;
  // Numeric addresses or original interface/family/index selectors. Empty
  // original Bind IP becomes wildcards; isolated is always 127.0.0.1:0.
  // Pure parsing never enumerates interfaces or resolves DNS. The owner must
  // resolve interface selectors through prepareNetworkBinding before startup.
  std::vector<std::string> bindAddresses{"127.0.0.1"};
  int listenPort = 0;
  bool enforceBind = false, checkBindOnStart = true, ignoreTemporaryIPv6 = true;
  NetworkProxy proxy;
  // 0 means unlimited. Positive values are exact configured KiB/s * 1024.
  int uploadBytesPerSecond = 0, downloadBytesPerSecond = 0;
  int seedingUploadBytesPerSecond = 0;
  bool seedingOnlyUpload = false;
  std::optional<core::AutoSpeedV1Preferences> classicAutoSpeed;
  std::optional<core::AutoSpeedV2Preferences> adaptiveAutoSpeed;
  bool autoSpeedActive(bool seedingOnly) const {
    return (classicAutoSpeed&&classicAutoSpeed->active(seedingOnly))
        ||(adaptiveAutoSpeed&&adaptiveAutoSpeed->active(seedingOnly));
  }
  bool includeUploadProtocol = false, includeDownloadProtocol = true;
  // Original LAN rates are a separate peer class, not an extra global cap.
  bool lanRates = false;
  int lanUploadBytesPerSecond = 0, lanDownloadBytesPerSecond = 0;
  // Retains verified provider lifetime; no caller boolean or version allowlist.
  std::shared_ptr<const VerifiedSocks4Capability> socks4Capability{};
  // Mainline uses a dedicated discovery service, never the torrent session's
  // DHT socket. dht above records semantic source permission for that service.
  std::string mainlineDirectory = "mldht";
  bool mainlineRestoreIdentity = true;
  int mainlinePort = 49001;
  bool mainlineIpv4 = true, mainlineIpv6 = true;
  bool mainlineBackupOnly = false, mainlinePeerBootstrapOnly = false;
  // Imported original startup facts, independent of payload IPv6. The planner
  // is enabled only by the original reader for default/wildcard binds; manually
  // constructed numeric service policies keep their established behavior.
  bool mainlineOriginalBindPlan = false;
  bool mainlineOriginalAutostart4 = true, mainlineOriginalAutostart6 = true;
  bool mainlineMultihoming4 = false, mainlineMultihoming6 = true;
  NetworkPolicyContext context = NetworkPolicyContext::Standard;
};
// Read only original rate/protocol/LAN values;creates no network route authority.
std::expected<NetworkPolicy,NetworkPolicyError> readNetworkRatePolicy(const core::Document*, bool autoSpeedAvailable = false);
struct TorrentNetworkSelection {
  bool publicNetwork = true, tor = false, i2p = false;
  bool dhtBackup = true, webSeeds = true;
  // Additional conservative restriction; ti->priv() is always enforced too.
  bool privateTorrent = false;
};

// nullptr is a missing config and selects pinned original defaults. The input is
// borrowed read-only; unknown keys, original bytes and edit state remain untouched.
// Known malformed/routing-incompatible settings fail instead of enabling fallback.
std::expected<NetworkPolicy, NetworkPolicyError> readNetworkPolicy(
    const core::Document* configuration, NetworkPolicyOptions options = {});
// Explicit mixed-mode reader; default I2P selection is configuration, never
// per-torrent/private-route authority. Saved rows still require exact networks.
std::expected<NetworkPolicy, NetworkPolicyError> readMixedNetworkPolicy(
    const core::Document* configuration, NetworkPolicyOptions options = {});

// Validate requested selectors without OS access (Options/live-rate planning).
std::expected<void, NetworkPolicyError> validateNetworkPolicy(const NetworkPolicy&);
// These pure operations create values only: no sessions, DNS, sockets, IO or probes.
// makeNetworkSettings requires resolved numeric selectors. Use the worker
// binding resolver before creating the actual session; unresolved names fail.
// Seeding-only is whole-session mode chosen by the owner, not per-torrent seeding.
std::expected<libtorrent::settings_pack, NetworkPolicyError> makeNetworkSettings(
    const NetworkPolicy&, bool seedingOnly = false);

// Call on decoded params AFTER resume/torrent sources are merged, BEFORE add.
// Explicit override flags prevent removed metadata/resume sources reappearing.
// No mutation on failure; unrelated params/flags remain unchanged. Subsequent
// tracker/webseed mutations must go through the same policy boundary.
// Only for actual saved selections read by managed storage; no Public
// remains refused. Known I2P/Tor legs stay saved but inactive. Standard applyTorrentNetworkPolicy stays strict for intake.
std::string existingTrackerRuntimeUrl(std::string savedUrl);
std::expected<void, NetworkPolicyError> applyExistingTorrentNetworkPolicy(
    const NetworkPolicy&, const TorrentNetworkSelection&, libtorrent::add_torrent_params&);
std::expected<void, NetworkPolicyError> applyTorrentNetworkPolicy(
    const NetworkPolicy&, const TorrentNetworkSelection&, libtorrent::add_torrent_params&);

} // namespace biglybtc::engine
