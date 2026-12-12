#include "runtime_console.hpp"
#include "mainline_dht.hpp"
#include "persistent_runtime_guard.hpp"

#if BIGLYBTC_ORIGINAL_MLDHT_IDENTITY_READER && __has_include(<libtorrent/biglybtc_mainline_identity.hpp>)
#define BIGLYBTC_HAS_ORIGINAL_MAINLINE_IDENTITY 1
#include "../adapters/mainline_identity.hpp"
#include <libtorrent/biglybtc_mainline_identity.hpp>
#if __has_include(<libtorrent/biglybtc_mainline_routing.hpp>)
#define BIGLYBTC_HAS_ORIGINAL_MAINLINE_ROUTING 1
#include <libtorrent/biglybtc_mainline_routing.hpp>
#else
#define BIGLYBTC_HAS_ORIGINAL_MAINLINE_ROUTING 0
#endif
#include "../adapters/state_file_io.hpp"
#include <atomic>
#include "../platform/module_symbols.hpp"
#include <tuple>
#else
#define BIGLYBTC_HAS_ORIGINAL_MAINLINE_IDENTITY 0
#define BIGLYBTC_HAS_ORIGINAL_MAINLINE_ROUTING 0
#endif

#include <libtorrent/alert_types.hpp>
#include <libtorrent/client_data.hpp>
#include <libtorrent/entry.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/kademlia/dht_state.hpp>
#include <libtorrent/socket_type.hpp>
#ifdef BIGLYBTC_MAINLINE_PEERS_SDK
#include <libtorrent/biglybtc_mainline_peers.hpp>
#endif
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
#include <libtorrent/biglybtc_mainline_swarm.hpp>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <initializer_list>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <thread>

namespace biglybtc::engine {
namespace {
namespace lt = libtorrent;
using Code = storage::ErrorCode;
using Node = std::pair<std::string, int>;
std::unexpected<storage::Error> error(Code code, const char* message) {
  return std::unexpected(storage::Error{code, message});
}
bool available(std::uint64_t value, std::uint64_t increment = 1) {
  return increment <= std::numeric_limits<std::uint64_t>::max() - value;
}
std::expected<Node, storage::Error> node(const Node& input, bool ipv4, bool ipv6) {
  if (input.first.empty() || input.first.size() > 253 || input.second < 1 || input.second > 65535) {
    return error(Code::InvalidFormat, "Invalid Mainline DHT bootstrap endpoint");
  }
  lt::error_code ec;
  const auto address = lt::make_address(input.first, ec);
  if (!ec) {
    if (address.is_unspecified() || address.is_multicast()
        || (address.is_v4() && (!ipv4 || address.to_v4().to_uint() == 0xffffffffu))
        || (address.is_v6() && !ipv6)) {
      return error(Code::Unsupported, "Unsupported Mainline DHT bootstrap address");
    }
    return Node{address.to_string(), input.second};
  }
  std::string host = input.first;
  for (char& c : host) {
    if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c + ('a' - 'A')); }
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.')) {
      return error(Code::InvalidFormat, "Invalid Mainline DHT bootstrap name");
    }
  }
  if (host.back() == '.') { host.pop_back(); }
  if (host.empty() || host.back() == '.' || host == "onion" || host == "i2p"
      || host == "onion.alt" || host == "i2p.alt" || host.ends_with(".onion") || host.ends_with(".i2p")
      || host.ends_with(".onion.alt") || host.ends_with(".i2p.alt")) {
    return error(Code::Unsupported, "Unsupported Mainline DHT bootstrap name");
  }
  if (std::ranges::all_of(host, [](char c) { return (c >= '0' && c <= '9') || c == '.'; })) {
    return error(Code::InvalidFormat, "Invalid numeric Mainline DHT bootstrap address");
  }
  std::size_t begin = 0;
  while (begin < host.size()) {
    const auto end = host.find('.', begin);
    const auto length = (end == std::string::npos ? host.size() : end) - begin;
    if (length == 0 || length > 63 || host[begin] == '-' || host[begin + length - 1] == '-') {
      return error(Code::InvalidFormat, "Invalid Mainline DHT bootstrap name");
    }
    if (end == std::string::npos) { break; }
    begin = end + 1;
  }
  return Node{std::move(host), input.second};
}
std::string endpoint(const Node& value) {
  return (value.first.find(':') == std::string::npos ? value.first : '[' + value.first + ']')
      + ':' + std::to_string(value.second);
}
constexpr std::size_t MaximumStateBytes = MainlineDhtService::MaximumStateBytes;
constexpr std::size_t MaximumContacts = MainlineDhtService::MaximumRoutingContacts;
constexpr std::size_t MaximumIdentities = MainlineDhtService::MaximumNodeIdentities;
using Address = lt::address;
using UdpEndpoint = lt::udp::endpoint;

bool knownKeys(const core::Node& value, std::initializer_list<std::string_view> allowed) {
  if (value.type != core::Node::Type::Dictionary || value.children.size() % 2 != 0) { return false; }
  std::set<std::string_view> seen;
  for (std::size_t i = 0; i < value.children.size(); i += 2) {
    const auto& key = value.children[i];
    if (key.type != core::Node::Type::Bytes || !seen.insert(key.bytes).second
        || std::find(allowed.begin(), allowed.end(), key.bytes) == allowed.end()) { return false; }
  }
  return true;
}
bool enabled(const Address& address, bool ipv4, bool ipv6) {
  return address.is_v4() ? ipv4 : ipv6;
}
bool unicastAddress(const Address& address) {
  if (address.is_unspecified() || address.is_multicast()) { return false; }
  if (address.is_v4()) {
    const auto value = address.to_v4().to_uint();
    // Exclude this-network, multicast, reserved and limited-broadcast ranges.
    return (value >> 24) != 0 && (value >> 24) < 224;
  }
  return !address.to_v6().is_v4_mapped() && address.to_v6().scope_id() == 0;
}
bool privateAddress(const Address& address) {
  if (address.is_v4()) {
    const auto value = address.to_v4().to_uint();
    return (value & 0xff000000u) == 0x0a000000u
        || (value & 0xfff00000u) == 0xac100000u
        || (value & 0xffff0000u) == 0xc0a80000u
        || (value & 0xffc00000u) == 0x64400000u
        || (value & 0xffff0000u) == 0xa9fe0000u || address.is_loopback();
  }
  const auto value = address.to_v6();
  return value.is_loopback() || value.is_link_local() || value.is_site_local()
      || (value.to_bytes()[0] & 0xfe) == 0xfc;
}
bool matchesBinding(const Address& address, const std::vector<Address>& bindings) {
  return std::ranges::any_of(bindings, [&](const auto& bound) {
    return address.is_v4() == bound.is_v4() && (bound.is_unspecified() || bound == address);
  });
}
bool permittedContact(const UdpEndpoint& contact, bool ipv4, bool ipv6,
    const std::vector<Address>& bindings) {
  const auto& address = contact.address();
  if (contact.port() == 0 || !unicastAddress(address) || !enabled(address, ipv4, ipv6)) { return false; }
  if (!privateAddress(address)) { return true; }
  // A cache cannot invent a private route. Explicit loopback fixtures are the
  // sole supported private contact scope; wildcard bindings do not authorise it.
  return address.is_loopback() && std::ranges::any_of(bindings, [&](const auto& bound) {
    return bound.is_loopback() && bound.is_v4() == address.is_v4();
  });
}
Address compactAddress(std::string_view value) {
  if (value.size() == 4) {
    lt::address_v4::bytes_type bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) { bytes[i] = static_cast<unsigned char>(value[i]); }
    return lt::address_v4(bytes);
  }
  lt::address_v6::bytes_type bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i) { bytes[i] = static_cast<unsigned char>(value[i]); }
  return lt::address_v6(bytes);
}
UdpEndpoint compactEndpoint(std::string_view value) {
  const auto size = value.size();
  const auto port = static_cast<unsigned short>((static_cast<unsigned char>(value[size - 2]) << 8)
      | static_cast<unsigned char>(value[size - 1]));
  return {compactAddress(value.substr(0, size - 2)), port};
}
bool zeroIdentity(std::string_view value) {
  return std::ranges::all_of(value.substr(0, 20), [](char byte) { return byte == 0; });
}

std::expected<lt::dht::dht_state, storage::Error> restoredState(const MainlineDhtOptions& options,
    bool ipv4, bool ipv6, const std::vector<Address>& bindings) {
  if (options.restoredState.size() > MaximumStateBytes || options.restoredNodes.size() > MainlineDhtService::MaximumNodes) {
    return error(Code::InvalidFormat, "Mainline DHT restored state exceeds its bounded format");
  }
  lt::dht::dht_state result;
  if (!options.restoredState.empty()) {
    // Validate strictly before LT's intentionally permissive state reader.
    // Unknown outer wrappers belong to the profile codec, never this parser.
    auto document = core::Document::parse(options.restoredState, {MaximumStateBytes, 256, 1024, 5});
    if (!document || !knownKeys(document->root(), {"dht state"}) || document->root().children.size() != 2) {
      return error(Code::InvalidFormat, "Invalid Mainline DHT state envelope");
    }
    const auto* state = document->find("dht state");
    if (!state || !knownKeys(*state, {"node-id", "nodes", "nodes6"})) {
      return error(Code::InvalidFormat, "Invalid Mainline DHT state fields");
    }
    std::size_t contacts = 0;
    for (const auto key : {"nodes", "nodes6"}) {
      const auto* values = state->find(key);
      if (!values) { continue; }
      if (values->type != core::Node::Type::List || values->children.size() > MaximumContacts - contacts) {
        return error(Code::InvalidFormat, "Mainline DHT routing contact limit or type");
      }
      contacts += values->children.size();
      for (const auto& value : values->children) {
        if (value.type != core::Node::Type::Bytes || (value.bytes.size() != 6 && value.bytes.size() != 18)) {
          return error(Code::InvalidFormat, "Invalid Mainline DHT compact contact");
        }
        const auto contact = compactEndpoint(value.bytes);
        if (contact.port() == 0 || !unicastAddress(contact.address())) {
          return error(Code::InvalidFormat, "Invalid Mainline DHT restored contact address or port");
        }
        // A valid cache survives a user disabling one address family. Its
        // contacts are discarded below; this is not cache corruption.
        if (enabled(contact.address(), ipv4, ipv6) && !permittedContact(contact, ipv4, ipv6, bindings)) {
          return error(Code::InvalidFormat, "Mainline DHT restored contact has an ineligible private route");
        }
      }
    }
    if (const auto* values = state->find("node-id")) {
      if (values->type != core::Node::Type::List || values->children.size() > MaximumIdentities) {
        return error(Code::InvalidFormat, "Mainline DHT node identity limit or type");
      }
      std::map<Address, std::string_view> identities;
      for (const auto& value : values->children) {
        if (value.type != core::Node::Type::Bytes || (value.bytes.size() != 24 && value.bytes.size() != 36)
            || zeroIdentity(value.bytes)) {
          return error(Code::InvalidFormat, "Invalid Mainline DHT address-specific node identity");
        }
        const auto address = compactAddress(value.bytes.substr(20));
        if (!unicastAddress(address)) { return error(Code::InvalidFormat, "Invalid Mainline DHT node identity address"); }
        const auto [at, inserted] = identities.emplace(address, value.bytes.substr(0, 20));
        if (!inserted && at->second != value.bytes.substr(0, 20)) {
          return error(Code::InvalidFormat, "Conflicting Mainline DHT identities for one address");
        }
      }
    }
    auto parameters = lt::read_session_params(lt::span<const char>(options.restoredState.data(), options.restoredState.size()),
        lt::session_handle::save_dht_state);
    result = std::move(parameters.dht_state); // Never restore settings/proxy/extensions.
  }
  // Both LT lists may contain either family (dht_tracker::state appends all
  // sockets to nodes). Rebuild them by actual address and deduplicate contacts.
  std::set<UdpEndpoint> contacts;
  for (const auto* values : {&result.nodes, &result.nodes6}) {
    for (const auto& contact : *values) {
      if (enabled(contact.address(), ipv4, ipv6)) { contacts.insert(contact); }
    }
  }
  for (const auto& hint : options.restoredNodes) {
    lt::error_code ec; const auto address = lt::make_address(hint.first, ec);
    // Legacy contacts are optional, untrusted hints. Bad or ineligible
    // contacts cannot poison an otherwise valid same-policy service startup.
    if (ec || hint.second < 1 || hint.second > 65535) { continue; }
    const UdpEndpoint contact(address, static_cast<unsigned short>(hint.second));
    if (!permittedContact(contact, ipv4, ipv6, bindings)) { continue; }
    if (contacts.size() < MaximumContacts) { contacts.insert(contact); }
  }
  if (contacts.size() > MaximumContacts) { return error(Code::InvalidFormat, "Merged Mainline DHT routing contact limit"); }
  result.nodes.clear(); result.nodes6.clear();
  for (const auto& contact : contacts) { (contact.address().is_v4() ? result.nodes : result.nodes6).push_back(contact); }
  std::erase_if(result.nids, [&](const auto& identity) {
    return !options.restoreIdentity || !enabled(identity.first, ipv4, ipv6) || !matchesBinding(identity.first, bindings);
  });
  std::set<Address> identities;
  std::erase_if(result.nids, [&](const auto& identity) { return !identities.insert(identity.first).second; });
  return result;
}

lt::dht::dht_state boundedCheckpoint(const lt::dht::dht_state& state, bool ipv4, bool ipv6,
    const std::vector<Address>& bindings) {
  lt::dht::dht_state result;
  std::set<Address> identities;
  for (const auto& identity : state.nids) {
    if (result.nids.size() == MaximumIdentities) { break; }
    if (!identity.second.is_all_zeros() && unicastAddress(identity.first) && enabled(identity.first, ipv4, ipv6)
        && matchesBinding(identity.first, bindings) && identities.insert(identity.first).second) { result.nids.push_back(identity); }
  }
  std::set<UdpEndpoint> contacts;
  for (const auto* values : {&state.nodes, &state.nodes6}) {
    for (const auto& contact : *values) {
      if (contacts.size() == MaximumContacts) { break; }
      if (permittedContact(contact, ipv4, ipv6, bindings)) { contacts.insert(contact); }
    }
  }
  for (const auto& contact : contacts) { (contact.address().is_v4() ? result.nodes : result.nodes6).push_back(contact); }
  return result;
}

#include "mainline_original_identity.inc"

#ifdef BIGLYBTC_MAINLINE_PEERS_SDK
struct MainlinePeerReplies {
  std::mutex mutex;
  std::vector<lt::tcp::endpoint> peers;
  std::uint64_t callbacks = 0;
  bool lost = false;
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
  std::optional<services::mainline_scrape::Aggregate> aggregate;
  std::size_t traversals = 0;
  bool swarmFinished = false;
  std::optional<services::mainline_scrape::Summary> swarm;
#endif
};

class MainlinePeerObserver final : public
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
    lt::BiglybtcMainlineSwarmObserver {
#else
    lt::BiglybtcMainlinePeerObserver {
#endif
public:
  explicit MainlinePeerObserver(std::weak_ptr<MainlinePeerReplies> receiver)
      : receiver_(std::move(receiver)) {}

  void on_peers(const std::vector<lt::tcp::endpoint>& candidates) noexcept override {
    const auto receiver = receiver_.lock();
    if (!receiver) { return; }
    std::scoped_lock lock(receiver->mutex);
    if (receiver->lost) { return; }
    if (!available(receiver->callbacks)) { receiver->lost = true; return; }
    ++receiver->callbacks;
    try {
      const auto count = std::min(candidates.size(), MainlineDhtService::MaximumPeers);
      for (const auto& candidate : std::span(candidates).first(count)) {
        if (receiver->peers.size() == MainlineDhtService::MaximumPeers) { break; }
        if (std::ranges::find(receiver->peers, candidate) == receiver->peers.end()) {
          receiver->peers.push_back(candidate);
        }
      }
    } catch (...) { receiver->lost = true; }
  }

#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
  void on_traversals(std::size_t count) noexcept override {
    if (const auto receiver = receiver_.lock()) {
      std::scoped_lock lock(receiver->mutex);
      receiver->traversals = count;
      receiver->swarmFinished = count == 0;
      if (count) { receiver->aggregate.emplace(); }
    }
  }

  void on_response(lt::span<const char> body) noexcept override {
    const auto receiver = receiver_.lock();
    if (!receiver) { return; }
    namespace scrape = services::mainline_scrape;
    const std::string_view bytes(body.data(), static_cast<std::size_t>(body.size()));
    auto sample = scrape::decode(bytes);
    if (!sample && sample.error() == scrape::Error::AmbiguousDialect) {
      sample = scrape::decode(bytes, scrape::Dialect::LibtorrentBFsd);
    }
    if (!sample || (!sample->seeds && !sample->peers && !sample->decodedPeerItems)) { return; }
    std::scoped_lock lock(receiver->mutex);
    if (receiver->aggregate && !receiver->aggregate->add(*sample)) {
      receiver->aggregate.reset();
    }
  }

  void on_traversal_complete() noexcept override {
    if (const auto receiver = receiver_.lock()) {
      std::scoped_lock lock(receiver->mutex);
      if (receiver->traversals && --receiver->traversals == 0) {
        receiver->swarmFinished = true;
        if (receiver->aggregate) {
          const auto summary = receiver->aggregate->finish();
          receiver->aggregate.reset();
          if (summary && summary->responses) { receiver->swarm = *summary; }
        }
      }
    }
  }
#endif

private:
  std::weak_ptr<MainlinePeerReplies> receiver_;
};
#endif

} // namespace

struct MainlineDhtService::Impl {
  struct Request {
    bool lookup = false, lookupIssued = false;
    unsigned short port = 0;
    bool announceIssued = false;
    std::uint64_t admission = 0;
#ifdef BIGLYBTC_MAINLINE_PEERS_SDK
    std::uint64_t observation = 0;
    std::shared_ptr<MainlinePeerReplies> replies;
#endif
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
    bool observeSwarm = false;
#endif
  };
  struct PeerProbe { UdpEndpoint endpoint; bool issued=false, finished=false; lt::sha1_hash nodeId{}; };
  struct ScrapeRound;
  struct RouteCheck { PeerProbe* probe=nullptr; std::uint64_t generation=0; ScrapeRound* scrape=nullptr; };
  struct RouteQueue {
    std::deque<RouteCheck> waiting;
    std::uint64_t next=0,issued=0,completed=0;
  };
  const std::thread::id worker = std::this_thread::get_id();
  // Declared before session: retained source/lease/provider survive its join.
  std::unique_ptr<OriginalWireIdentity> originalIdentity;
  std::unique_ptr<lt::session> session;
  struct DispersedHashOrder {
    bool operator()(const lt::sha1_hash& a,const lt::sha1_hash& b)const noexcept{
      // Sorting by suffix spreads neighbouring dispatches across Kademlia
      // prefixes. The actual info hash sent on the wire is unchanged.
      for(std::size_t i=20;i-->0;){const auto x=static_cast<unsigned char>(a.data()[i]),y=static_cast<unsigned char>(b.data()[i]);if(x!=y){return x<y;}}
      return false;
    }
  };
  std::map<lt::sha1_hash, Request,DispersedHashOrder> requests;
#ifdef BIGLYBTC_MAINLINE_PEERS_SDK
  std::uint64_t lastPeerObservation = 0;
#endif
  // Bound registrations independently from paced network work. Round-robin
  // prevents newly rearmed early hashes starving a large library's tail.
  std::optional<lt::sha1_hash> requestCursor;
  unsigned requestCredits=1;
  std::chrono::steady_clock::time_point requestRefill{};
  std::set<Node> nodes;
  std::vector<Node> pendingNodes;
  // Map entries are never erased/reused before session join. Their stable
  // addresses are opaque client_data cookies, never dereferenced by LT.
  std::map<Node,PeerProbe> peerProbes;
  // One typed live-table query in flight per local node. Generations are
  // never reused; each next query is issued only after the previous alert.
  // Dead UDP probes never enter these queues or block another endpoint.
  std::map<lt::sha1_hash,RouteQueue> routeQueues;
  std::vector<Address> bindings;
  MainlineDhtStatus status;
  bool ipv4 = false, ipv6 = false, running = false;
  // LT starts DHT before creating listen sockets when there is no router DNS
  // delay. Preserve warm state until real sockets exist, then wait for EACH
  // initial node's bootstrap callback before submitting the caller's round.
  bool deferredStartup = false, bootstrapPending = false;
  std::string deferredBootstrap;
  std::size_t bootstrapCompletions = 0, expectedBootstraps = 0;
  unsigned short port = 0;

#include "mainline_scrape_runtime.inc"

  ~Impl(){session.reset();} // Join before stable correlation slots are destroyed.
  std::expected<void, storage::Error> check() const {
    if (std::this_thread::get_id() != worker) { return error(Code::Busy, "Mainline DHT requires its owner worker"); }
    if (status.phase == MainlineDhtPhase::Closed) { return error(Code::Cancelled, "Mainline DHT is closed"); }
    if (status.phase == MainlineDhtPhase::Failed) { return error(Code::Io, "Mainline DHT is unavailable"); }
    return {};
  }
  std::unexpected<storage::Error> fail(const char* message, bool lost = false) {
    status.phase = MainlineDhtPhase::Failed;
    status.listenPort = 0;
    status.observationsLost |= lost;
    requests.clear(); pendingNodes.clear(); status.activeHashes = 0;
    session.reset(); // Joins this service only; no borrowed owner or callbacks.
    if(originalIdentity){status.originalIdentityJoined=true;(void)originalIdentity->observe(nullptr,status,true);}
    routeQueues.clear(); peerProbes.clear();
    scrapeCookies.clear();scrapeRounds.clear();completedScrapes.clear();activeScrape=0;
    return error(Code::Io, message);
  }
  std::expected<Request*, storage::Error> request(lt::sha1_hash hash, std::uint64_t admission) {
    if (hash.is_all_zeros()) { return error(Code::InvalidFormat, "Invalid Mainline DHT info hash"); }
    auto found = requests.find(hash);
    if (found == requests.end()) {
      if (requests.size() == MaximumActiveHashes) { return error(Code::Busy, "Mainline DHT active hash limit"); }
      found = requests.try_emplace(hash).first;
      status.activeHashes = requests.size();
    }
    if (found->second.admission != admission) {
      found->second = Request{};
      found->second.admission = admission;
    }
    return &found->second;
  }
  bool validPeer(const lt::tcp::endpoint& peer) const {
    const auto& address = peer.address();
    return peer.port() != 0 && !address.is_unspecified() && !address.is_multicast()
        && (address.is_v4() ? ipv4 && address.to_v4().to_uint() != 0xffffffffu : ipv6);
  }
};

MainlineDhtService::MainlineDhtService(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
MainlineDhtService::~MainlineDhtService() = default;

std::expected<std::unique_ptr<MainlineDhtService>, storage::Error> MainlineDhtService::create(
    const NetworkPolicy& policy, const MainlineDhtOptions& options) {
  try {
    // Reject before constructing LT, including before any DNS/socket activity.
    if (policy.mode != NetworkMode::Normal || !policy.dht) {
      return error(Code::Unsupported, "Mainline DHT is not enabled by the resolved public policy");
    }
    if (policy.proxy.kind != NetworkProxyKind::None) {
      return error(Code::Unsupported, "Proxied Mainline DHT has no qualified UDP route");
    }
    if (options.port < 1 || options.port > 65535 || (!options.ipv4 && !options.ipv6)) {
      return error(Code::InvalidFormat, "Invalid Mainline DHT listener options");
    }
    if (policy.listenPort != 0 && options.port == policy.listenPort) {
      return error(Code::Conflict, "Mainline DHT and transfer ports must be distinct");
    }
    if (options.bootstrapNodes.size() > MaximumNodes) {
      return error(Code::Unsupported, "Mainline DHT bootstrap node limit");
    }
    auto valid = validateNetworkPolicy(policy);
    if (!valid) { return error(Code::Unsupported, "Mainline DHT requires a valid network policy"); }
    if (!detail::persistentRuntimeQualified()) {
      return error(Code::Unsupported, "Mainline DHT requires the source-bound runtime provider");
    }
    auto impl = std::make_unique<Impl>();
    impl->ipv4 = options.ipv4 && policy.mainlineIpv4;
    impl->ipv6 = options.ipv6 && policy.ipv6 && policy.mainlineIpv6;
    const bool peerOnly = options.onlyPeerBootstrap || policy.mainlinePeerBootstrapOnly;
    impl->port = static_cast<unsigned short>(options.port);
    auto selected = policy;
    selected.bindAddresses.clear();
    for (const auto& text : policy.bindAddresses) {
      lt::error_code ec;
      const auto address = lt::make_address(text, ec);
      if (ec) { return error(Code::Unsupported, "Mainline DHT requires resolved numeric source bindings"); }
      if ((address.is_v4() && impl->ipv4) || (address.is_v6() && impl->ipv6)) {
        selected.bindAddresses.push_back(text); impl->bindings.push_back(address);
      }
    }
    if (selected.bindAddresses.empty()) { return error(Code::Unsupported, "Mainline DHT has no enabled bound family"); }
    auto original=OriginalWireIdentity::create(options,policy,impl->bindings,impl->ipv4,impl->ipv6,impl->port);
    if(!original){return std::unexpected(original.error());}
    impl->originalIdentity=std::move(*original);impl->status.originalIdentityRequested=bool(impl->originalIdentity);
    selected.ipv6 = impl->ipv6;
    selected.listenPort = options.port;
    for(const auto& address:selected.bindAddresses){detail::runtimeConsole("dht.policy")<<" service=Mainline address="<<detail::consoleText(address)<<" port="<<selected.listenPort<<'\n'<<std::flush;}
    selected.incomingTcp = selected.outgoingTcp = selected.incomingUtp = selected.outgoingUtp = false;
    selected.httpTrackers = selected.udpTrackers = selected.webSeeds = selected.pex = false;
    selected.lsd = selected.upnp = selected.natpmp = selected.dht = false;
    auto settings = makeNetworkSettings(selected);
    if (!settings) { return error(Code::Unsupported, "Mainline DHT network binding cannot be represented"); }
    std::set<Node> configured;
    std::string bootstrap;
    for (const auto& input : options.bootstrapNodes) {
      auto normalized = node(input, impl->ipv4, impl->ipv6);
      if (!normalized) { return std::unexpected(normalized.error()); }
      if (!configured.insert(*normalized).second) { return error(Code::Conflict, "Duplicate Mainline DHT bootstrap node"); }
      if (!peerOnly) {
        if (!bootstrap.empty()) { bootstrap += ','; }
        bootstrap += endpoint(*normalized);
      }
    }
    if (!peerOnly) { impl->nodes = std::move(configured); }
    using Settings = lt::settings_pack;
    settings->set_bool(Settings::enable_dht, true); // Only this dedicated service.
    settings->set_str(Settings::dht_bootstrap_nodes, bootstrap); // Empty stays empty.
    settings->set_bool(Settings::dht_enforce_node_id, true);
    settings->set_int(Settings::dht_max_peers_reply, static_cast<int>(MaximumPeers));
    settings->set_int(Settings::dht_max_peers, static_cast<int>(MaximumPeers));
    settings->set_int(Settings::dht_max_torrents, static_cast<int>(MaximumActiveHashes));
    settings->set_int(Settings::dht_max_dht_items, static_cast<int>(MaximumActiveHashes));
    settings->set_int(Settings::alert_queue_size, 1024);
    settings->set_int(Settings::alert_mask, static_cast<int>(lt::alert_category::status
        | lt::alert_category::error | lt::alert_category::dht_operation));
    auto restored = restoredState(options, impl->ipv4, impl->ipv6, impl->bindings);
    if (!restored) { return std::unexpected(restored.error()); }
    if(impl->originalIdentity){restored->nids.clear();} // Native cache is contacts only, never original-root authority.
    if (!restored->nodes.empty() || !restored->nodes6.empty() || !restored->nids.empty()) {
      impl->deferredStartup = impl->bootstrapPending = true;
      impl->deferredBootstrap = bootstrap;
      settings->set_int(Settings::alert_mask, static_cast<int>(lt::alert_category::status
          | lt::alert_category::error | lt::alert_category::dht_operation | lt::alert_category::dht));
      settings->set_bool(Settings::enable_dht, false);
      settings->set_str(Settings::dht_bootstrap_nodes, "");
    }
    if(impl->originalIdentity){
      impl->deferredStartup=true;impl->deferredBootstrap=bootstrap;
      settings->set_bool(Settings::enable_dht,false);settings->set_str(Settings::dht_bootstrap_nodes,"");
    }
    lt::session_params parameters(std::move(*settings));
    parameters.dht_state = std::move(*restored);
    parameters.extensions.clear(); // No default torrent plugins or hidden handles.
    impl->session = std::make_unique<lt::session>(std::move(parameters));
    if(impl->originalIdentity){
      auto installed=impl->originalIdentity->install(*impl->session);
      if(!installed){return std::unexpected(installed.error());}
    }
    return std::unique_ptr<MainlineDhtService>(new MainlineDhtService(std::move(impl)));
  } catch (const std::bad_alloc&) { return error(Code::Io, "Mainline DHT allocation failed"); }
  catch (...) { return error(Code::Io, "Mainline DHT startup failed"); }
}

std::expected<void, storage::Error> MainlineDhtService::lookup(
    lt::sha1_hash hash, std::uint64_t admission, [[maybe_unused]] bool observeSwarm) {
  try {
    auto valid = impl_->check(); if (!valid) { return valid; }
    auto requested = impl_->request(hash, admission); if (!requested) { return std::unexpected(requested.error()); }
    (*requested)->lookup = true;
    (*requested)->lookupIssued = false;
#ifdef BIGLYBTC_MAINLINE_PEERS_SDK
    (*requested)->replies.reset();
#endif
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
    (*requested)->observeSwarm = observeSwarm;
#endif
    return {};
  } catch (...) { return impl_->fail("Mainline DHT lookup registration failed"); }
}
std::expected<bool, storage::Error> MainlineDhtService::lookupAfterPeerBootstrap(
    lt::sha1_hash hash, std::uint64_t admission) {
  if (const auto valid = impl_->check(); !valid) { return std::unexpected(valid.error()); }
  const auto prior = impl_->requests.find(hash);
  if (prior != impl_->requests.end() && prior->second.admission == admission) {
    const auto& request = prior->second;
    if (request.lookup && !request.lookupIssued) { return false; }
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
    if (request.observeSwarm && request.replies) {
      std::scoped_lock lock(request.replies->mutex);
      if (!request.replies->swarmFinished || request.replies->swarm || request.replies->callbacks) { return false; }
    }
#endif
  }
  const auto started = lookup(hash, admission, true);
  if (!started) { return std::unexpected(started.error()); }
  return true;
}
std::expected<void, storage::Error> MainlineDhtService::announce(
    lt::sha1_hash hash, unsigned short actualPeerPort, std::uint64_t admission) {
  try {
    auto valid = impl_->check(); if (!valid) { return valid; }
    if (actualPeerPort == 0 || actualPeerPort == impl_->port) {
      return error(Code::InvalidFormat, "Mainline DHT requires the distinct actual transfer port");
    }
    auto requested = impl_->request(hash, admission); if (!requested) { return std::unexpected(requested.error()); }
    if ((*requested)->port != 0 && (*requested)->port != actualPeerPort) {
      return error(Code::Conflict, "Mainline DHT hash already has a different announcement port");
    }
    (*requested)->port = actualPeerPort;
    (*requested)->announceIssued = false;
#ifdef BIGLYBTC_MAINLINE_PEERS_SDK
    (*requested)->replies.reset();
#endif
    return {};
  } catch (...) { return impl_->fail("Mainline DHT announce registration failed"); }
}
std::expected<void, storage::Error> MainlineDhtService::addNode(const Node& input) {
  try {
    auto valid = impl_->check(); if (!valid) { return valid; }
    auto normalized = node(input, impl_->ipv4, impl_->ipv6);
    if (!normalized) { return std::unexpected(normalized.error()); }
    if (impl_->nodes.contains(*normalized)) { return error(Code::Conflict, "Duplicate Mainline DHT bootstrap node"); }
    if (impl_->nodes.size() == MaximumNodes) { return error(Code::Busy, "Mainline DHT bootstrap node limit"); }
    impl_->nodes.insert(*normalized);
    impl_->pendingNodes.push_back(*normalized);
    return {};
  } catch (...) { return impl_->fail("Mainline DHT node submission failed"); }
}
std::expected<void, storage::Error> MainlineDhtService::addPeerNode(const Node& input) {
  try {
    auto valid=impl_->check(); if(!valid){return valid;}
    lt::error_code ec; const auto address=lt::make_address(input.first,ec);
    if(ec||input.second<1||input.second>65535){return error(Code::InvalidFormat,"Invalid numeric Mainline PORT node");}
    const UdpEndpoint endpoint(address,static_cast<unsigned short>(input.second));
    if(!permittedContact(endpoint,impl_->ipv4,impl_->ipv6,impl_->bindings)){
      return error(Code::Unsupported,"Mainline PORT node is outside the current route policy");
    }
    const Node key{address.to_string(),input.second};
    if(impl_->peerProbes.contains(key)){return error(Code::Conflict,"Mainline PORT node was already probed");}
    if(impl_->peerProbes.size()==MaximumNodes){return error(Code::Busy,"Mainline PORT lifetime probe limit");}
    impl_->peerProbes.try_emplace(key,Impl::PeerProbe{endpoint});
    return {};
  }catch(...){return impl_->fail("Mainline PORT node registration failed");}
}
std::expected<void, storage::Error> MainlineDhtService::forget(lt::sha1_hash hash) {
  auto valid = impl_->check(); if (!valid) { return valid; }
  impl_->requests.erase(hash); impl_->status.activeHashes = impl_->requests.size();
  return {};
}

std::expected<std::vector<MainlineDhtPeers>, storage::Error> MainlineDhtService::poll() {
  try {
    auto valid = impl_->check(); if (!valid) { return std::unexpected(valid.error()); }
    if(impl_->originalIdentity){
      auto source=impl_->originalIdentity->validate();
      if(!source){return impl_->fail("Original Mainline identity source changed");}
      auto observed=impl_->originalIdentity->observe(impl_->session.get(),impl_->status);
      if(!observed){return impl_->fail("Original Mainline identity lifecycle failed",true);}
    }
    std::vector<lt::alert*> alerts;
    impl_->session->pop_alerts(&alerts); // This is the only consumer of this session.
    std::vector<MainlineDhtPeers> output;
#ifndef BIGLYBTC_MAINLINE_PEERS_SDK
    std::map<lt::sha1_hash, std::vector<lt::tcp::endpoint>> results;
#endif
    for (const auto* alert : alerts) {
      if (lt::alert_cast<lt::alerts_dropped_alert>(alert)) { return impl_->fail("Mainline DHT alerts were lost", true); }
      if (const auto* failed=lt::alert_cast<lt::listen_failed_alert>(alert)) {
        detail::runtimeConsole("dht.listen")<<" service=Mainline address="<<failed->address.to_string()<<" port="<<failed->port<<" result=failed code="<<failed->error.value()<<" error="<<detail::consoleText(failed->error.message())<<'\n'<<std::flush;
        return impl_->fail("Mainline DHT source binding failed");
      }
      if (impl_->bootstrapPending && lt::alert_cast<lt::dht_bootstrap_alert>(alert)) {
        if (impl_->bootstrapCompletions == MaximumIdentities) { return impl_->fail("Mainline DHT bootstrap completion limit", true); }
        ++impl_->bootstrapCompletions;
      }
      if (const auto* listening = lt::alert_cast<lt::listen_succeeded_alert>(alert)) {
        detail::runtimeConsole("dht.listen")<<" service=Mainline address="<<listening->address.to_string()<<" port="<<listening->port<<" result=bound"<<'\n'<<std::flush;
        if (listening->socket_type == lt::socket_type_t::utp) {
          if (listening->port != impl_->port) { return impl_->fail("Mainline DHT listener changed port"); }
          if(impl_->originalIdentity){
            if(!impl_->originalIdentity->listener(listening->address,impl_->port)){return impl_->fail("Original Mainline identity listener changed address");}
          }else{
            impl_->status.listenPort = impl_->port;impl_->status.phase = MainlineDhtPhase::Listening;
          }
        }
      }
      if(const auto* response=lt::alert_cast<lt::dht_direct_response_alert>(alert)){
        if(impl_->acceptScrape(*response)){continue;}
        const auto* cookie=response->userdata.get<Impl::PeerProbe>();
        const auto found=std::ranges::find_if(impl_->peerProbes,[&](const auto& row){return &row.second==cookie;});
        if(found==impl_->peerProbes.end()||!found->second.issued||found->second.finished){continue;}
        auto& probe=found->second; probe.finished=true; // Error/timeout consumes this one-shot too.
        const auto packet=response->response();
        if(response->endpoint!=probe.endpoint||packet.type()!=lt::bdecode_node::dict_t
            ||packet.dict_find_string_value("y")!="r"){continue;}
        const auto result=packet.dict_find_dict("r");
        if(!result){continue;}
        const auto id=result.dict_find_string("id");
        if(!id||id.string_length()!=20||lt::sha1_hash(id.string_ptr()).is_all_zeros()){continue;}
        probe.nodeId=lt::sha1_hash(id.string_ptr());
        if(impl_->originalIdentity&&impl_->originalIdentity->socketRouting()){
          auto live=impl_->originalIdentity->routing(*impl_->session,probe.endpoint.address().is_v4(),std::pair{probe.nodeId,probe.endpoint});
          if(!live){return impl_->fail("Original Mainline PORT socket proof failed",true);}
          if(live->local!=probe.nodeId&&live->matched){
            if(!available(impl_->status.peerBootstrapProgress)){return impl_->fail("Mainline PORT progress overflow",true);}
            ++impl_->status.peerBootstrapProgress;
          }
          continue;
        }
        // The RPC callback posts before node_seen(). This synchronous call is
        // an executor barrier and selects an ACTUAL local node ID. Saved
        // contacts include replacements, so they are NOT routing proof.
        const auto state=impl_->session->session_state(lt::session_handle::save_dht_state);
        const auto local=std::ranges::find_if(state.dht_state.nids,[&](const auto& row){
          return row.first.is_v4()==probe.endpoint.address().is_v4()
              &&(!row.second.is_all_zeros()||(impl_->originalIdentity&&impl_->originalIdentity->localId(row.second)));
        });
        if(local==state.dht_state.nids.end()||local->second==probe.nodeId){continue;}
        auto& queue=impl_->routeQueues[local->second];
        if(queue.next==UINT64_MAX){return impl_->fail("Mainline PORT routing generation overflow",true);}
        queue.waiting.push_back({&probe,++queue.next});
        if(queue.waiting.size()==1){
          queue.issued=queue.waiting.front().generation;
          impl_->session->dht_live_nodes(local->second);
        }
        continue;
      }
      if(const auto* table=lt::alert_cast<lt::dht_live_nodes_alert>(alert)){
        auto found=impl_->routeQueues.find(table->node_id);
        if(found==impl_->routeQueues.end()||found->second.waiting.empty()){continue;}
        auto& queue=found->second; const auto request=queue.waiting.front();
        if(request.generation!=queue.issued||queue.issued<=queue.completed||table->num_nodes()<0){
          return impl_->fail("Mainline PORT routing correlation was lost",true);
        }
        if(request.scrape){
          auto& round=*request.scrape;
          impl_->issueScrape(round,*table);
          if(round.pendingTables){--round.pendingTables;}
          if(!round.pendingTables&&round.finished==round.issued){impl_->finishScrape(round);}
        }else{
          const auto entries=table->nodes();
          const bool live=std::ranges::any_of(entries,[&](const auto& row){
            return row.first==request.probe->nodeId&&row.second==request.probe->endpoint;
          });
          if(live){
            if(!available(impl_->status.peerBootstrapProgress)){return impl_->fail("Mainline PORT progress overflow",true);}
            ++impl_->status.peerBootstrapProgress;
          }
        }
        queue.completed=request.generation;queue.waiting.pop_front();
        if(!queue.waiting.empty()){
          queue.issued=queue.waiting.front().generation;
          impl_->session->dht_live_nodes(table->node_id);
        }
        continue;
      }
#ifndef BIGLYBTC_MAINLINE_PEERS_SDK
      const auto* reply = lt::alert_cast<lt::dht_get_peers_reply_alert>(alert);
      if (!reply || !impl_->requests.contains(reply->info_hash)) { continue; }
      if (!available(impl_->status.replies)) { return impl_->fail("Mainline DHT reply counter overflow", true); }
      if (reply->num_peers() < 0) { return impl_->fail("Invalid Mainline DHT peer count", true); }
      ++impl_->status.replies;
      auto& peers = results[reply->info_hash];
      // A lookup may return more peers than this poll can deliver. The bound
      // is on local delivery, so other hashes and future polls remain active.
      if (peers.size() == MaximumPeers) { continue; }
      for (const auto& peer : reply->peers()) {
        if (!impl_->validPeer(peer) || std::ranges::find(peers, peer) != peers.end()) { continue; }
        peers.push_back(peer);
        if (peers.size() == MaximumPeers) { break; }
      }
#endif
    }
#ifdef BIGLYBTC_MAINLINE_PEERS_SDK
    for (const auto& [hash, request] : impl_->requests) {
      if (!request.replies) { continue; }
      std::vector<lt::tcp::endpoint> peers;
      std::uint64_t callbacks;
      std::optional<services::mainline_scrape::Summary> swarm;
      {
        std::scoped_lock lock(request.replies->mutex);
        if (request.replies->lost) {
          impl_->status.observationsLost = true;
          continue;
        }
        callbacks = std::exchange(request.replies->callbacks, 0);
        peers.swap(request.replies->peers);
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
        swarm = std::exchange(request.replies->swarm, std::nullopt);
#endif
      }
      if (!callbacks && !swarm) { continue; }
      if (!available(impl_->status.replies, callbacks)) {
        return impl_->fail("Mainline DHT reply counter overflow", true);
      }
      impl_->status.replies += callbacks;
      std::erase_if(peers, [&](const auto& peer) { return !impl_->validPeer(peer); });
      output.push_back({hash, std::move(peers), request.admission, request.observation, swarm});
    }
#else
    output.reserve(results.size());
    for (auto& [hash, peers] : results) { output.push_back({hash, std::move(peers)}); }
#endif
    if (impl_->deferredStartup && (impl_->status.phase == MainlineDhtPhase::Listening
        ||(impl_->originalIdentity&&impl_->originalIdentity->listenerSeen()))) {
      if(impl_->originalIdentity){auto fresh=impl_->originalIdentity->validate();if(!fresh){return impl_->fail("Original Mainline identity changed before enable");}}
      lt::settings_pack start;
      start.set_str(lt::settings_pack::dht_bootstrap_nodes, impl_->deferredBootstrap);
      start.set_bool(lt::settings_pack::enable_dht, true);
      impl_->session->apply_settings(start);
      impl_->deferredStartup = false;
    }
    // Bootstrap DNS can delay LT construction. A warm startup also needs actual
    // routing bootstrap completion: an early lookup sees no nodes and finishes
    // empty. Count all initial sockets, so an empty family's callback cannot
    // release a different family's restored contacts prematurely.
    if (!impl_->running) {
      impl_->running = impl_->session->is_dht_running();
      if(impl_->originalIdentity&&impl_->running){
        auto adopted=impl_->originalIdentity->observe(impl_->session.get(),impl_->status);
        if(!adopted){return impl_->fail("Original Mainline identity adoption failed",true);}
        impl_->running=impl_->status.originalIdentityActive;
        if(impl_->running){impl_->status.listenPort=impl_->port;impl_->status.phase=MainlineDhtPhase::Listening;}
      }
      if (impl_->running && impl_->bootstrapPending) {
        const auto initial = impl_->session->session_state(lt::session_handle::save_dht_state);
        impl_->expectedBootstraps = initial.dht_state.nids.size();
        if (impl_->expectedBootstraps == 0 || impl_->expectedBootstraps > MaximumIdentities) {
          return impl_->fail("Mainline DHT initial node count is unavailable", true);
        }
      }
    }
    if (impl_->running) {
      for (const auto& value : impl_->pendingNodes) { impl_->session->add_dht_node(value); }
      impl_->pendingNodes.clear();
      if (impl_->bootstrapPending && impl_->bootstrapCompletions >= impl_->expectedBootstraps) {
        lt::settings_pack steady;
        steady.set_int(lt::settings_pack::alert_mask, static_cast<int>(lt::alert_category::status
            | lt::alert_category::error | lt::alert_category::dht_operation));
        impl_->session->apply_settings(steady);
        impl_->bootstrapPending = false;
      }
    }
    if (impl_->running && !impl_->bootstrapPending) {
      for(auto& [key,probe]:impl_->peerProbes){
        (void)key; if(probe.issued){continue;}
        lt::entry ping(lt::entry::dictionary_type{}); ping["q"]="ping";
        impl_->session->dht_direct_request(probe.endpoint,ping,lt::client_data_t(&probe));
        probe.issued=true;
      }
      const auto dispatchNow=std::chrono::steady_clock::now();
      if(dispatchNow>=impl_->requestRefill){impl_->requestCredits=1;impl_->requestRefill=dispatchNow+std::chrono::milliseconds{125};}
      auto next=impl_->requestCursor?impl_->requests.upper_bound(*impl_->requestCursor):impl_->requests.begin();
      for(std::size_t visited=0;visited<impl_->requests.size()&&impl_->requestCredits;++visited){
        if(next==impl_->requests.end()){next=impl_->requests.begin();}
        auto& [hash,request]=*next++;impl_->requestCursor=hash;
        if((!request.lookup||request.lookupIssued)&&(request.port==0||request.announceIssued)){continue;}
        --impl_->requestCredits;
#ifdef BIGLYBTC_MAINLINE_PEERS_SDK
        if (!available(impl_->lastPeerObservation)) { return impl_->fail("Mainline lookup generation overflow", true); }
        request.observation = ++impl_->lastPeerObservation;
        request.replies = std::make_shared<MainlinePeerReplies>();
        auto observer = std::make_shared<MainlinePeerObserver>(request.replies);
#endif
        if (request.lookup && !request.lookupIssued) {
          if (!available(impl_->status.lookups)) { return impl_->fail("Mainline DHT request counter overflow", true); }
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
          // The observed announce owns the ordinary peer lookup and its paired scrape.
          if (request.port == 0 || request.announceIssued) {
            if (request.observeSwarm) { impl_->session->biglybtc_observe_mainline_swarm({hash, 0, observer}); }
            else { impl_->session->biglybtc_observe_mainline_peers({hash, 0, observer}); }
          }
#elif defined(BIGLYBTC_MAINLINE_PEERS_SDK)
          impl_->session->biglybtc_observe_mainline_peers({hash, 0, observer});
#else
          impl_->session->dht_get_peers(hash);
#endif
          request.lookupIssued = true;
          ++impl_->status.lookups;
        }
        if (request.port != 0 && !request.announceIssued) {
          if (!available(impl_->status.announces)) { return impl_->fail("Mainline DHT request counter overflow", true); }
#ifdef BIGLYBTC_MAINLINE_SWARM_SDK
          impl_->session->biglybtc_observe_mainline_swarm({hash, request.port, observer});
#elif defined(BIGLYBTC_MAINLINE_PEERS_SDK)
          impl_->session->biglybtc_observe_mainline_peers({hash, request.port, observer});
#else
          impl_->session->dht_announce(hash, request.port);
#endif
          request.announceIssued = true;
          ++impl_->status.announces;
        }
      }
    }
    if(impl_->activeScrape){
      auto& round=impl_->scrapeRounds.at(impl_->activeScrape);
      if(!round.started&&impl_->running&&!impl_->bootstrapPending){
        round.started=true;
        if(impl_->originalIdentity&&impl_->originalIdentity->socketRouting()){
          for(const auto v4:{true,false}){
            if(!(v4?impl_->ipv4:impl_->ipv6)){continue;}
            auto table=impl_->originalIdentity->routing(*impl_->session,v4);
            if(!table){return impl_->fail("Original Mainline scrape socket proof failed",true);}
            impl_->issueScrapeNodes(round,table->local,table->nodes);
          }
          if(round.finished==round.issued){impl_->finishScrape(round);}
        }else{
        const auto state=impl_->session->session_state(lt::session_handle::save_dht_state);
        for(const auto& [address,id]:state.dht_state.nids){
          if((id.is_all_zeros()&&!(impl_->originalIdentity&&impl_->originalIdentity->localId(id)))
              ||!enabled(address,impl_->ipv4,impl_->ipv6)){continue;}
          auto& queue=impl_->routeQueues[id];
          if(queue.next==UINT64_MAX){return impl_->fail("Mainline scrape routing generation overflow",true);}
          queue.waiting.push_back({nullptr,++queue.next,&round});++round.pendingTables;
          if(queue.waiting.size()==1){queue.issued=queue.waiting.front().generation;impl_->session->dht_live_nodes(id);}
        }
        if(!round.pendingTables){impl_->finishScrape(round);}
        }
      }
      if(!round.closed&&std::chrono::steady_clock::now()>=round.deadline){impl_->finishScrape(round,true);}
    }
    for (const auto& batch : output) {
      if (!available(impl_->status.deliveredPeers, batch.peers.size())) { return impl_->fail("Mainline DHT peer counter overflow", true); }
      impl_->status.deliveredPeers += batch.peers.size();
    }
    impl_->reclaimScrapes();
    return output;
  } catch (...) { return impl_->fail("Mainline DHT polling failed", true); }
}
std::expected<std::uint64_t,storage::Error> MainlineDhtService::scrape(lt::sha1_hash hash,
    services::mainline_scrape::Dialect dialect,bool noSeeds) {
  auto valid=impl_->check();if(!valid){return std::unexpected(valid.error());}
  if(hash.is_all_zeros()||(dialect!=services::mainline_scrape::Dialect::OriginalBFse
      &&dialect!=services::mainline_scrape::Dialect::LibtorrentBFsd)){
    return error(Code::InvalidFormat,"Invalid Mainline scrape hash/dialect");
  }
  // Counts outstanding/undelivered work, not completed lifetime rounds.
  impl_->reclaimScrapes();
  if(impl_->activeScrape||impl_->scrapeRounds.size()>=64||impl_->completedScrapes.size()>=64||impl_->nextScrape==UINT64_MAX){
    return error(Code::Busy,"Mainline scrape pending/unconsumed bound");
  }
  try{
    const auto number=++impl_->nextScrape;auto& round=impl_->scrapeRounds.try_emplace(number).first->second;
    round.number=number;round.hash=hash;round.dialect=dialect;round.noSeeds=noSeeds;
    round.deadline=std::chrono::steady_clock::now()+std::chrono::minutes(15);impl_->activeScrape=number;return number;
  }catch(...){return error(Code::Io,"Cannot retain bounded Mainline scrape");}
}
std::expected<void,storage::Error> MainlineDhtService::cancelScrape(std::uint64_t number) {
  auto valid=impl_->check();if(!valid){return valid;}
  const auto found=impl_->scrapeRounds.find(number);
  if(found!=impl_->scrapeRounds.end()){
    found->second.cancelled=true;impl_->finishScrape(found->second);
  }
  std::erase_if(impl_->completedScrapes,[&](const auto& row){return row.round==number;});
  impl_->reclaimScrapes();return {};
}
std::expected<std::vector<MainlineDhtScrape>,storage::Error> MainlineDhtService::takeScrapes() {
  auto valid=impl_->check();if(!valid){return std::unexpected(valid.error());}
  auto result=std::move(impl_->completedScrapes);impl_->completedScrapes.clear();return result;
}
std::expected<std::string, storage::Error> MainlineDhtService::checkpoint() {
  try {
    auto valid = impl_->check(); if (!valid) { return std::unexpected(valid.error()); }
    if (!impl_->running || impl_->status.phase != MainlineDhtPhase::Listening) {
      return error(Code::Busy, "Mainline DHT checkpoint requires its running bound listener");
    }
    if(impl_->originalIdentity){auto fresh=impl_->originalIdentity->validate();if(!fresh){return std::unexpected(fresh.error());}}
    auto parameters = impl_->session->session_state(lt::session_handle::save_dht_state);
    parameters.dht_state = boundedCheckpoint(parameters.dht_state, impl_->ipv4, impl_->ipv6, impl_->bindings);
    if(impl_->originalIdentity){parameters.dht_state.nids.clear();}
    const auto bytes = lt::write_session_params_buf(parameters, lt::session_handle::save_dht_state);
    if (bytes.size() > MaximumStateBytes) { return error(Code::Io, "Mainline DHT checkpoint exceeded its bounded format"); }
    return std::string(bytes.begin(), bytes.end());
  } catch (...) { return error(Code::Io, "Mainline DHT checkpoint failed"); }
}

std::expected<void, storage::Error> MainlineDhtService::close() {
  if (std::this_thread::get_id() != impl_->worker) { return error(Code::Busy, "Mainline DHT requires its owner worker"); }
  if (impl_->status.phase == MainlineDhtPhase::Closed) {
    return impl_->originalIdentity?impl_->originalIdentity->observe(nullptr,impl_->status,true):std::expected<void,storage::Error>{};
  }
  impl_->session.reset(); // Actual network thread retirement precedes success.
  std::expected<void,storage::Error> retired;
  if(impl_->originalIdentity){impl_->status.originalIdentityJoined=true;retired=impl_->originalIdentity->observe(nullptr,impl_->status,true);}
  impl_->requests.clear(); impl_->nodes.clear(); impl_->pendingNodes.clear(); impl_->routeQueues.clear(); impl_->peerProbes.clear();
  impl_->scrapeCookies.clear();impl_->scrapeRounds.clear();impl_->completedScrapes.clear();impl_->activeScrape=0;
  impl_->status.activeHashes = 0; impl_->status.listenPort = 0; impl_->status.phase = MainlineDhtPhase::Closed;
  return retired;
}
MainlineDhtStatus MainlineDhtService::status() const noexcept {
  if (std::this_thread::get_id() != impl_->worker) {
    MainlineDhtStatus unavailable; unavailable.phase = MainlineDhtPhase::Failed; unavailable.observationsLost = true;
    return unavailable;
  }
  auto result=impl_->status;
  result.scrapeRetainedRounds=impl_->scrapeRounds.size();result.scrapeQueuedResults=impl_->completedScrapes.size();
  for(const auto& [number,round]:impl_->scrapeRounds){(void)number;result.scrapePendingProbes+=round.issued-round.finished;}
  return result;
}

} // namespace biglybtc::engine
