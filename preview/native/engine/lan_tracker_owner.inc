// SPDX-License-Identifier: GPL-2.0-or-later
#ifdef BIGLYBTC_LAN_TRACKER
static bool lanLocalAddress(const QHostAddress& address) {
  if (address.protocol() != QAbstractSocket::IPv4Protocol) { return false; }
  bool ipv4 = false;
  const auto value = address.toIPv4Address(&ipv4);
  return ipv4 && ((value >> 24) == 10 || (value >> 24) == 127 ||
      (value >> 20) == 0xac1 || (value >> 16) == 0xc0a8 || (value >> 16) == 0xa9fe);
}

bool lanRouteCurrent() const {
  return session && network && networkBinding && !poisoned && !transferError && !removalLost &&
      network->mode == NetworkMode::Normal && network->proxy.kind == NetworkProxyKind::None &&
      network->outgoingTcp && network->incomingTcp && networkBindingCurrent(*networkBinding);
}

std::unique_ptr<lan::TrackerTransport> openLan(const storage::ProfileLease& lease) const {
  const auto config = storage::ConfigFile::load(lease, "biglybt.config");
  if (!config && config.error().code != storage::ErrorCode::Missing) { return {}; }
  const auto lookup = [&](std::string_view key) { return config ? config->document().find(key) : nullptr; };
  for (const auto key : {"PluginInfo.azlocaltracker.enabled", "Plugin.azlocaltracker.Plugin.localtracker.enable"}) {
    const auto* enabled = lookup(key);
    if (enabled && (enabled->type != core::Node::Type::Integer || enabled->integer != 1)) { return {}; }
  }
  const auto port = session->listen_port();
  if (!port) { return {}; }

  const auto& binds = networkBinding->effective.bindAddresses;
  const auto wildcard = std::ranges::find(binds, "0.0.0.0") != binds.end();
  QHostAddress local;
  std::optional<QNetworkInterface> multicast;
  int prefix = 0;
  for (const auto& interface : QNetworkInterface::allInterfaces()) {
    if (!interface.flags().testFlag(QNetworkInterface::IsUp) ||
        interface.flags().testFlag(QNetworkInterface::IsLoopBack)) { continue; }
    for (const auto& entry : interface.addressEntries()) {
      const auto address = entry.ip();
      if (!lanLocalAddress(address) || address.isLoopback() || entry.prefixLength() <= 0 ||
          (!wildcard && std::ranges::find(binds, address.toString().toStdString()) == binds.end())) { continue; }
      if (!local.isNull()) { return {}; }
      local = address;
      prefix = entry.prefixLength();
      if (interface.flags().testFlag(QNetworkInterface::CanMulticast)) { multicast = interface; }
    }
  }
  if (local.isNull() && binds.size() == 1) {
    const QHostAddress address(QString::fromStdString(binds.front()));
    if (lanLocalAddress(address) && address.isLoopback()) { local = address; prefix = 8; }
  }
  if (local.isNull()) { return {}; }

  std::vector<lan::UdpEndpoint> peers;
  if (const auto* extra = lookup("Plugin.azlocaltracker.Plugin.localtracker.autoadd")) {
    if (extra->type != core::Node::Type::Bytes || extra->bytes.size() > 4096) { return {}; }
    const auto hosts = QString::fromUtf8(extra->bytes.data(), static_cast<qsizetype>(extra->bytes.size()))
        .split(u';', Qt::SkipEmptyParts);
    for (const auto& host : hosts) {
      const QHostAddress address(host.trimmed());
      if (lanLocalAddress(address) && address != local && address.isInSubnet(local, prefix) &&
          std::ranges::none_of(peers, [&](const auto& peer) { return peer.address == address; })) {
        peers.push_back({address});
      }
    }
  }
  if (!multicast && peers.empty()) { return {}; }

  std::array<unsigned char, 20> nonce{};
  if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) { return {}; }
  const auto id = QByteArray(reinterpret_cast<const char*>(nonce.data()), nonce.size()).toHex().toStdString();
  const quint16 udp = network->incomingUtp ? port : 0;
  return lan::TrackerTransport::open({id, "BiglyBTC", local, local, port, udp, 0},
      0, std::move(peers), std::move(multicast), 0);
}

bool lanActive(const Managed& value) const {
  return !value.lanLookup.empty() && value.token && value.token->number == value.status.admission &&
      value.status.retained && !value.stop && !value.removing && !value.manualPaused &&
      !value.policyHeld && !value.status.failure && value.handle.is_valid() &&
      (value.status.phase == ManagedPhase::Downloading || value.status.phase == ManagedPhase::Seeding);
}

void advanceLan() noexcept {
  try {
    if (!lanRouteCurrent()) { closeLan(); return; }
    const auto now = Clock::now();
    if (!lanTracker) {
      const auto* lease = managedLease ? managedLease : regularTrackerLease.get();
      if (!lease || now < lanNextOpen) { return; }
      lanNextOpen = now + 30s;
      lanTracker = openLan(*lease);
      if (!lanTracker) { return; }
    }

    std::map<std::string, Managed*, std::less<>> current;
    std::vector<lan::TrackerTarget> targets;
    for (const auto& [key, member] : managed) {
      static_cast<void>(key);
      auto& value = *member;
      const auto seed = value.status.phase == ManagedPhase::Seeding;
      if (tagRateProblem || !lanActive(value) || targets.size() == lan::TrackerTransport::MaximumTargets ||
          !current.emplace(value.lanLookup, &value).second) {
        value.lanCounts.reset();
        continue;
      }
      if (value.lanCounts && value.lanCounts->seeding != seed) { value.lanCounts.reset(); }
      targets.push_back({value.lanLookup, value.status.admission, seed});
    }
    if (!lanTracker->updateTargets(targets, now)) { closeLan(); return; }
    const auto sample = lanTracker->poll(now);
    if (!lanTracker->port()) { closeLan(); return; }
    lanInstances = static_cast<int>(sample.instances);
    const auto match = [&](const std::string& hash, std::uint64_t admission) -> Managed* {
      const auto found = current.find(hash);
      if (found == current.end() || found->second->status.admission != admission) { return nullptr; }
      return found->second;
    };
    const auto connect = [&](const Managed& value, const lan::DiscoveredPeer& peer) {
      const auto address = lt::address_v4(peer.address.toIPv4Address());
      const auto flags = network->outgoingUtp && peer.udp == peer.tcp ? lt::pex_utp : lt::pex_flags_t{};
      value.handle.connect_peer({address, peer.tcp}, lt::peer_info::lsd, flags);
    };
    for (const auto& round : sample.completed) {
      if (auto* value = match(round.hash, round.admission)) {
        value->lanCounts = Managed::LanCounts{round.seeders, round.leechers, round.announcePeers,
            value->status.phase == ManagedPhase::Seeding};
        for (const auto& peer : round.peers) { connect(*value, peer); }
      }
    }
    for (const auto& candidate : sample.incoming) {
      if (const auto* value = match(candidate.hash, candidate.admission)) { connect(*value, candidate.peer); }
    }
  } catch (...) { closeLan(); }
}

std::optional<RpcLanTracker> rpcLanTracker(const Managed* value) const {
  if (!lanTracker || !lanRouteCurrent()) { return {}; }
  RpcLanTracker result{lanInstances, value && !tagRateProblem && lanActive(*value) &&
      lanTracker->tracking(value->lanLookup, value->status.admission)};
  if (result.running) {
    result.seeders = result.leechers = result.peers = 0;
    if (value->lanCounts) {
      result.seeders = value->lanCounts->seeders;
      result.leechers = value->lanCounts->leechers;
      result.peers = value->lanCounts->peers;
    }
    const auto next = lanTracker->next(value->lanLookup, value->status.admission);
    const auto now = Clock::now();
    if (next && *next > now) {
      result.nextSeconds = std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch() + (*next - now)).count();
    }
  }
  return result;
}
#else
void advanceLan() noexcept {}
#endif

void closeLan(bool announce = false) noexcept {
#ifdef BIGLYBTC_LAN_TRACKER
  if (lanTracker) {
    lanTracker->close(announce && lanRouteCurrent());
    lanTracker.reset();
    for (const auto& [key, member] : managed) {
      static_cast<void>(key);
      member->lanCounts.reset();
    }
    lanInstances = 0;
  }
#else
  static_cast<void>(announce);
#endif
}
