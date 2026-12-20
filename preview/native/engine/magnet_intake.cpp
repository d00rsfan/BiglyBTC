#include "../adapters/rpc_identity_store.hpp"
#include "../platform/utf8_path.hpp"
#include "original_filename_policy.hpp"
#include "magnet_intake.hpp"
#include "source_bound_magnet.hpp"
#include "../adapters/durable_intake_receipt.hpp"
#include "../adapters/profile_file_snapshot.hpp"
#include "../adapters/torrent_intake.hpp"

#include "biglybtc/torrent_layout.hpp"

#include <libtorrent/address.hpp>
#include <libtorrent/torrent_info.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <exception>
#include <memory>
#include <new>
#include <string_view>
#include <utility>

namespace biglybtc::engine {
namespace {
namespace fs = std::filesystem;
using Error = storage::Error;
using Code = storage::ErrorCode;
using Node = core::Node;
namespace files = storage::detail;
using platform::pathFromUtf8;
using platform::pathToUtf8;
constexpr std::string_view Active = "MagnetPlugin.active.magnets";
constexpr std::string_view Recovery = "Plugin.Magnet URI Handler.MagnetPlugin.recover.magnets";
constexpr std::string_view Destination = "BiglyBTC.pending.destination";
constexpr std::string_view Networks = "BiglyBTC.pending.networks";
constexpr std::string_view SubmittedUri = "BiglyBTC.pending.submitted_uri";
constexpr std::string_view RpcId = "BiglyBTC.pending.rpc.id";
constexpr std::string_view RpcDirectory = "BiglyBTC.pending.rpc.directory";
constexpr std::string_view RpcPause = "BiglyBTC.pending.rpc.autopause";
constexpr std::string_view RpcName = "BiglyBTC.pending.rpc.name";
constexpr std::string_view Version = "BiglyBTC.pending.version";
constexpr std::size_t MaximumUri = 64 * 1024;
constexpr std::size_t MaximumPending = 128;
constexpr std::size_t MaximumMetadata = 32 * 1024 * 1024;
struct Failure { Error error; };
[[noreturn]] void fail(Code code, std::string message) { throw Failure{{code, std::move(message)}}; }
void require(bool value, Code code, const char* message) { if (!value) { fail(code, message); } }
template<class T> T take(std::expected<T, Error> value) {
  if (!value) { throw Failure{std::move(value.error())}; }
  return std::move(*value);
}
void take(std::expected<void, Error> value) { if (!value) { throw Failure{std::move(value.error())}; } }
std::string b(std::string_view value) { return std::to_string(value.size()) + ':' + std::string(value); }
std::string integer(std::int64_t value) { return 'i' + std::to_string(value) + 'e'; }
std::string lower(std::string_view value) {
  std::string result(value);
  for (auto& c : result) { if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c + ('a' - 'A')); } }
  return result;
}
int hexDigit(char c) {
  if (c >= '0' && c <= '9') { return c - '0'; }
  if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
  if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
  return -1;
}
std::string decode(std::string_view text) {
  std::string result;
  for (std::size_t n = 0; n < text.size(); ++n) {
    unsigned char c = static_cast<unsigned char>(text[n]);
    if (c == '%') {
      require(n + 2 < text.size() && hexDigit(text[n + 1]) >= 0 && hexDigit(text[n + 2]) >= 0,
          Code::InvalidFormat, "Malformed percent escape in magnet");
      c = static_cast<unsigned char>(hexDigit(text[n + 1]) * 16 + hexDigit(text[n + 2])); n += 2;
    } else if (c == '+') { c = ' '; }
    require(c >= 32 && c != 127, Code::InvalidFormat, "Control byte in magnet parameter");
    result.push_back(static_cast<char>(c));
  }
  return result;
}
std::string unhex(std::string_view value, std::size_t bytes) {
  require(value.size() == bytes * 2, Code::InvalidFormat, "Incorrect magnet hash length");
  std::string result(bytes, '\0');
  for (std::size_t n = 0; n < bytes; ++n) {
    require(hexDigit(value[n * 2]) >= 0 && hexDigit(value[n * 2 + 1]) >= 0, Code::InvalidFormat, "Non-hexadecimal magnet hash");
    result[n] = static_cast<char>(hexDigit(value[n * 2]) * 16 + hexDigit(value[n * 2 + 1]));
  }
  return result;
}
std::string unbase32(std::string_view value) {
  require(value.size() == 32, Code::InvalidFormat, "Incorrect base32 magnet hash length");
  std::string result;
  unsigned int bits = 0, count = 0;
  for (char c : value) {
    if (c >= 'a' && c <= 'z') { c = static_cast<char>(c - ('a' - 'A')); }
    const int digit = c >= 'A' && c <= 'Z' ? c - 'A' : c >= '2' && c <= '7' ? c - '2' + 26 : -1;
    require(digit >= 0, Code::InvalidFormat, "Invalid base32 magnet hash");
    bits = (bits << 5) | static_cast<unsigned>(digit); count += 5;
    if (count >= 8) { count -= 8; result.push_back(static_cast<char>((bits >> count) & 255)); }
  }
  return result;
}
std::string base32(const core::TorrentHash& hash) {
  constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
  std::string result;
  unsigned int bits = 0, count = 0;
  for (const auto byte : hash.bytes()) {
    bits = (bits << 8) | std::to_integer<unsigned>(byte); count += 8;
    while (count >= 5) { count -= 5; result += alphabet[(bits >> count) & 31]; }
  }
  if (count) { result += alphabet[(bits << (5 - count)) & 31]; }
  return result;
}
void pathShape(const fs::path& path) {
  require(path.is_absolute() && path.lexically_normal() == path && path.native().size() <= 4096
      && path.native().find(fs::path::value_type{}) == fs::path::string_type::npos, Code::UnsafePath, "Magnet path must be absolute and normalized");
  for (const auto& part : path.relative_path()) {
    require(part != "." && part != ".." && !part.empty(), Code::UnsafePath, "Unsafe magnet path component");
  }
}
files::StateDescriptor directory(const fs::path& path) {
  pathShape(path);
  auto opened = files::openStatePathDirectory(path);
  require(opened.has_value(), Code::UnsafePath, "Magnet path contains an inaccessible or symbolic directory");
  return std::move(*opened);
}
fs::path profilePath(const storage::ProfileLease& lease) {
  require(lease.valid(), Code::UnsafePath, "Magnet operation requires a held profile lease");
  auto path = files::stateDirectoryPath(lease.directoryHandle());
  require(path.has_value(), Code::UnsafePath, "Cannot identify held profile");
  auto check = directory(*path);
  const auto opened = files::stateStamp(check.get());
  const auto held = files::stateStamp(lease.directoryHandle());
  require(opened && held && files::sameStateIdentity(*opened, *held), Code::Conflict, "Held profile path changed");
  return std::move(*path);
}
int port(std::string_view text) {
  unsigned value = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
  require(!text.empty() && parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size()
      && value >= 1 && value <= 65535, Code::InvalidFormat, "Invalid magnet endpoint port");
  return static_cast<int>(value);
}
libtorrent::tcp::endpoint numericPeer(std::string_view value) {
  const auto colon = value.rfind(':');
  require(colon != std::string_view::npos, Code::InvalidFormat, "Magnet peer hint has no port");
  auto host = value.substr(0, colon);
  if (host.starts_with('[') && host.ends_with(']')) { host = host.substr(1, host.size() - 2); }
  libtorrent::error_code error;
  const auto address = libtorrent::make_address(std::string(host), error);
  require(!error, Code::Unsupported, "Only numeric magnet peer hints are supported");
  return {address, static_cast<unsigned short>(port(value.substr(colon + 1)))};
}
void policy(NetworkPolicyError error) {
  fail(error.code == NetworkPolicyErrorCode::Memory ? Code::Io
      : error.code == NetworkPolicyErrorCode::Unsupported ? Code::Unsupported : Code::InvalidFormat,
      "Magnet network policy rejected field: " + error.field);
}
bool i2pTracker(std::string_view url) {
  if (!url.starts_with("http://") || url.size()>2048 || url.find_first_of("\r\n\t ")!=std::string_view::npos || url.find('\0')!=std::string_view::npos) { return false; }
  auto authority=url.substr(7); authority=authority.substr(0,authority.find_first_of("/?#"));
  const auto colon=authority.find(':'); const auto host=authority.substr(0,colon);
  if(host.size()!=60 || !host.ends_with(".b32.i2p") || !std::all_of(host.begin(),host.begin()+52,[](char c){return (c>='a'&&c<='z')||(c>='2'&&c<='7');})) { return false; }
  if(colon!=std::string_view::npos) { (void)port(authority.substr(colon+1)); }
  return true;
}
// Match the pinned Java recovery parser: raw lhs is case-insensitive net,
// raw value is internalised without percent decoding or numbered-key aliases.
bool originalI2pNetwork(std::string_view uri){
  auto query=uri.substr(8);
  while(!query.empty()){
    const auto end=query.find('&');const auto field=query.substr(0,end);const auto equal=field.find('=');
    if(equal!=std::string_view::npos&&lower(field.substr(0,equal))=="net"&&lower(field.substr(equal+1))=="i2p"){return true;}
    if(end==std::string_view::npos){break;}query.remove_prefix(end+1);
  }return false;
}
std::vector<std::string> choices(MagnetNetwork network) {
  return network==MagnetNetwork::I2p?std::vector<std::string>{"I2P"}:network==MagnetNetwork::PublicAndI2p?std::vector<std::string>{"Public","I2P"}:std::vector<std::string>{"Public"};
}
std::string magnetNetworkName(std::string name) {
  const auto normal=lower(name);
  if(normal=="public"){return "Public";}
  if(normal=="i2p"){return "I2P";}
  return name;
}
std::string magnetArgumentName(std::string_view value) {
  auto name=lower(decode(value));
  const auto dot=name.rfind('.');
  if(dot!=std::string::npos&&dot+1<name.size()
      &&std::all_of(name.begin()+static_cast<std::ptrdiff_t>(dot+1),name.end(),[](char c){return c>='0'&&c<='9';})){
    name.resize(dot);
  }
  return name;
}
MagnetNetwork selection(const std::vector<std::string>& values) {
  bool pub=false,i2p=false;
  require(!values.empty()&&values.size()<=2,Code::Unsupported,"Unsupported magnet network set");
  for(const auto& value:values) { require(value=="Public"||value=="I2P",Code::Unsupported,"Unsupported magnet network"); if(value=="Public"){require(!pub,Code::InvalidFormat,"Duplicate magnet network");pub=true;}else{require(!i2p,Code::InvalidFormat,"Duplicate magnet network");i2p=true;} }
  return pub?(i2p?MagnetNetwork::PublicAndI2p:MagnetNetwork::Public):MagnetNetwork::I2p;
}
libtorrent::add_torrent_params parameters(const PendingMagnet& intent, const NetworkPolicy& network) {
  require(intent.trackers.size() <= 128 && intent.webSeeds.size() <= 128 && intent.peers.size() <= 256
      && intent.dhtNodes.size() <= 128, Code::InvalidFormat, "Over-limit typed magnet sources");
  libtorrent::add_torrent_params params;
  params.info_hashes = intent.requested; params.name = intent.displayName;
  params.trackers.assign(intent.trackers.begin(), intent.trackers.end());
  params.url_seeds.assign(intent.webSeeds.begin(), intent.webSeeds.end());
  params.peers.assign(intent.peers.begin(), intent.peers.end());
  params.dht_nodes.assign(intent.dhtNodes.begin(), intent.dhtNodes.end());
  if(intent.network==MagnetNetwork::Public) {
    const auto accepted=applyTorrentNetworkPolicy(network,{},params); if(!accepted){policy(accepted.error());}
  } else {
    require(intent.webSeeds.empty()&&intent.peers.empty()&&intent.dhtNodes.empty(),Code::Unsupported,"I2P magnet has unsupported external source hints");
    std::vector<std::string> privateTrackers;
    std::erase_if(params.trackers,[&](const auto& url){if(i2pTracker(url)){privateTrackers.push_back(url);return true;}return false;});
    if(intent.network==MagnetNetwork::I2p) { require(params.trackers.empty(),Code::Unsupported,"Pure I2P magnet contains a Public tracker"); }
    else { const auto accepted=applyTorrentNetworkPolicy(network,{},params);if(!accepted){policy(accepted.error());} }
    require(privateTrackers.size()<=4,Code::Unsupported,"I2P magnet tracker bound");
    params.trackers.insert(params.trackers.end(),privateTrackers.begin(),privateTrackers.end());
    params.flags|=libtorrent::torrent_flags::disable_dht|libtorrent::torrent_flags::disable_lsd|libtorrent::torrent_flags::disable_pex;
  }
  return params;
}
PendingMagnet parse(std::string_view uri,std::optional<fs::path> destination,bool stopped,
    const NetworkPolicy& network,MagnetNetwork context=MagnetNetwork::Public,bool identityOnly=false) {
  require(uri.size() <= MaximumUri && uri.starts_with("magnet:?") && uri.find('#') == std::string_view::npos,
      Code::InvalidFormat, "Invalid or over-limit magnet URI");
  if (destination) { pathShape(*destination); }
  std::optional<std::string> v1, v2;
  PendingMagnet result;
  result.uri = uri; result.destination = std::move(destination); result.stopped = stopped;
  std::vector<std::string> selectedNetworks;
  auto query = uri.substr(8);
  std::size_t fields = 0;
  while (!query.empty()) {
    require(++fields <= 512, Code::InvalidFormat, "Too many magnet parameters");
    const auto ampersand = query.find('&');
    const auto field = query.substr(0, ampersand);
    const auto equals = field.find('=');
    require(equals != std::string_view::npos && equals != 0, Code::InvalidFormat, "Malformed magnet query field");
    const auto key = magnetArgumentName(field.substr(0,equals));
    if(identityOnly&&key!="xt"){
      if(ampersand==std::string_view::npos){break;}
      query.remove_prefix(ampersand+1);
      continue;
    }
    require(!field.starts_with("maggot_sha1"),Code::Unsupported,"Maggot metadata requires its own I2P adapter");
    const auto value = decode(field.substr(equals + 1));
    if (key == "xt") {
      const auto lc = lower(value);
      if (lc.starts_with("urn:btih:")) {
        auto hash = value.size() - 9 == 40 ? unhex(std::string_view(value).substr(9), 20) : unbase32(std::string_view(value).substr(9));
        require(!v1 || *v1 == hash, Code::Conflict, "Conflicting magnet v1 hashes"); v1 = std::move(hash);
      } else if (lc.starts_with("urn:btmh:1220")) {
        auto hash = unhex(std::string_view(value).substr(13), 32);
        require(!v2 || *v2 == hash, Code::Conflict, "Conflicting magnet v2 hashes"); v2 = std::move(hash);
      } else { fail(Code::Unsupported, "Unsupported magnet exact-topic hash"); }
    } else if (key == "tr" || key == "ws") {
      require(value.size() <= 4096 && !value.empty(), Code::InvalidFormat, "Invalid magnet source URL");
      auto& output = key == "tr" ? result.trackers : result.webSeeds;
      require(output.size() < 128, Code::InvalidFormat, "Too many magnet sources");
      output.push_back(value);
    } else if (key == "dn") {
      require(value.size() <= 512, Code::InvalidFormat, "Magnet display name exceeds limit"); result.displayName = value;
    } else if (key == "net") {
      auto name=magnetNetworkName(value);
      if(std::find(selectedNetworks.begin(),selectedNetworks.end(),name)==selectedNetworks.end()){selectedNetworks.push_back(std::move(name));}
    } else if (key == "x.pe" || key == "xsource") {
      require(result.peers.size() < 128, Code::InvalidFormat, "Too many magnet peer hints"); result.peers.push_back(numericPeer(value));
    } else if (key == "dht") {
      require(result.dhtNodes.size() < 128, Code::InvalidFormat, "Too many magnet DHT hints");
      const auto colon = value.rfind(':');
      require(colon != std::string::npos, Code::InvalidFormat, "Magnet DHT hint has no port");
      auto host = value.substr(0, colon);
      if (host.starts_with('[') && host.ends_with(']')) { host = host.substr(1, host.size() - 2); }
      result.dhtNodes.emplace_back(std::move(host), port(std::string_view(value).substr(colon + 1)));
    } else if (key == "xs" || key == "as" || key == "fl" || key == "so") {
      fail(Code::Unsupported, "Explicit metadata URL/file selection needs its own bounded adapter");
    }
    if (ampersand == std::string_view::npos) { break; }
    query.remove_prefix(ampersand + 1);
  }
  require(v1 || v2, Code::InvalidFormat, "Magnet has no actual requested hash");
  if (v1) { result.requested.v1.assign(v1->data()); }
  if (v2) { result.requested.v2.assign(v2->data()); }
  require((!v1 || result.requested.has_v1()) && (!v2 || result.requested.has_v2()), Code::InvalidFormat, "Zero magnet hash is not admissible");
  const auto& original = v1 ? *v1 : *v2;
  auto shortHash = core::TorrentHash::parse(std::string_view(original).substr(0, 20));
  require(shortHash.has_value(), Code::InvalidFormat, "Invalid original magnet recovery identity"); result.hash = *shortHash;
  if(identityOnly){return result;}
  result.networks=selectedNetworks.empty()?choices(context==MagnetNetwork::I2p?MagnetNetwork::I2p:MagnetNetwork::Public):std::move(selectedNetworks);
  result.network=selection(result.networks);
  require(context==MagnetNetwork::PublicAndI2p||result.network==context,Code::Unsupported,"Magnet network exceeds explicit import context");
  const auto admitted = parameters(result, network);
  result.trackers.assign(admitted.trackers.begin(), admitted.trackers.end());
  result.webSeeds.assign(admitted.url_seeds.begin(), admitted.url_seeds.end());
  result.peers.assign(admitted.peers.begin(), admitted.peers.end());
  result.dhtNodes.assign(admitted.dht_nodes.begin(), admitted.dht_nodes.end());
  return result;
}
core::Document document(std::string bytes, std::size_t maximum = 4 * 1024 * 1024) {
  core::Limits limits; limits.inputBytes = maximum; limits.stringBytes = maximum;
  auto parsed = core::Document::parse(std::move(bytes), limits);
  require(parsed && parsed->root().type == Node::Type::Dictionary, Code::InvalidFormat, "Invalid pending magnet document");
  return std::move(*parsed);
}
void put(core::Document& doc, std::string_view key, std::string value) {
  require(doc.replaceValue(key, std::move(value)).has_value(), Code::InvalidFormat, "Pending magnet config edit exceeds limits");
}
std::string raw(const core::Document& doc, const Node& node) { return doc.originalBytes().substr(node.begin, node.end - node.begin); }
std::string text(const Node* value, std::string fallback = {}) {
  if (!value) { return fallback; }
  require(value->type == Node::Type::Bytes, Code::InvalidFormat, "Invalid pending magnet text"); return std::string(value->bytes);
}
std::int64_t number(const Node* value, std::int64_t fallback) {
  if (!value) { return fallback; }
  require(value->type == Node::Type::Integer, Code::InvalidFormat, "Invalid pending magnet integer"); return value->integer;
}
struct Configuration { std::optional<storage::ConfigFile> file; core::Document doc; };
Configuration load(const storage::ProfileLease& lease) {
  require(lease.valid(), Code::UnsafePath, "Pending magnets require a held profile lease");
  auto file = storage::ConfigFile::load(lease, "biglybt.config", {});
  if (file) {
    require(file->recoverySource() == storage::RecoverySource::Primary, Code::Conflict, "Resolve configuration recovery before pending magnet changes");
    auto doc = document(file->document().originalBytes());
    return {std::move(*file), std::move(doc)};
  }
  if (file.error().code != Code::Missing) { throw Failure{file.error()}; }
  for (const auto* name : {"biglybt.config", "biglybt.config.bak", "biglybt.config.saving"}) {
    const auto candidate = files::stateStampAt(lease.directoryHandle(), name);
    require(candidate && !*candidate, Code::Conflict, "Pending magnet config has unresolved candidates");
  }
  return {std::nullopt, document("de")};
}
bool recoveryEnabled(const Configuration& c) {
  const auto value = number(c.doc.find(Recovery), 1);
  require(value == 0 || value == 1, Code::InvalidFormat, "Invalid original magnet recovery setting"); return value == 1;
}
const Node* active(const Configuration& c) {
  const auto* map = c.doc.find(Active);
  require(!map || (map->type == Node::Type::Dictionary && map->children.size() / 2 <= MaximumPending),
      Code::InvalidFormat, "Invalid or over-limit original magnet recovery map"); return map;
}
void save(Configuration& c, storage::ProfileLease& lease) {
  // Never overwrite a different interrupted save in the same config namespace.
  const auto saving = files::stateStampAt(lease.directoryHandle(), "biglybt.config.saving");
  require(saving && !*saving, Code::Conflict, "Resolve existing config saving file before pending magnet update");
  if (c.file) { c.file->document() = std::move(c.doc); take(c.file->save(lease)); }
  else { (void)take(storage::ConfigFile::createMissing(lease, "biglybt.config", c.doc.serialize(), {})); }
}
std::string mapChange(const Configuration& c, std::string_view key, std::optional<std::string_view> replacement) {
  std::string result = "d";
  const auto* map = active(c);
  bool found = false;
  if (map) {
    for (std::size_t n = 0; n < map->children.size(); n += 2) {
      if (map->children[n].bytes == key) {
        found = true;
        if (replacement) { result += raw(c.doc, map->children[n]) + std::string(*replacement); }
      } else { result += raw(c.doc, map->children[n]) + raw(c.doc, map->children[n + 1]); }
    }
  }
  if (!found && replacement) { result += b(key) + std::string(*replacement); }
  return result + 'e';
}
PendingMagnet row(const Configuration& c, const Node& node, std::string_view key, const NetworkPolicy& network) {
  require(node.type == Node::Type::Dictionary, Code::InvalidFormat, "Pending magnet row is not a map");
  const auto hash = text(node.find("hash"));
  require(hash.size() == 20, Code::Unsupported, "Unsupported original pending hash width");
  auto parsedHash = core::TorrentHash::parse(hash);
  require(parsedHash && base32(*parsedHash) == key, Code::InvalidFormat, "Original pending hash/key mismatch");
  auto args = text(node.find("args"));
  require(args.size() <= MaximumUri, Code::InvalidFormat, "Pending query exceeds limit");
  if (args.starts_with('?')) { args.erase(args.begin()); }
  const auto* other = node.find("other_metadata");
  require(!other || other->type == Node::Type::Dictionary, Code::InvalidFormat, "Invalid pending other_metadata");
  std::optional<fs::path> destination;
  if (other && other->find(Destination)) {
    require(number(other->find(Version), -1) == (other->find(RpcPause) ? 2 : 1), Code::Unsupported, "Unsupported native pending version");
    destination = pathFromUtf8(text(other->find(Destination)));
  }
  const auto state = number(node.find("ss"), 2);
  require(state >= 1 && state <= 3, Code::InvalidFormat, "Invalid original magnet start state");
  MagnetNetwork context=MagnetNetwork::Public;
  if(other&&other->find(Networks)) {
    const auto* saved=other->find(Networks);require(saved->type==Node::Type::List,Code::InvalidFormat,"Malformed pending network context");
    std::vector<std::string> values;for(const auto& value:saved->children){values.push_back(text(&value));}context=selection(values);
  } else {
    // Original Java rows encode explicit network choices in their args.
    const auto query=args.starts_with("magnet:?")?std::string_view(args).substr(8):std::string_view(args);
    std::vector<std::string> values;auto remaining=query;
    while(!remaining.empty()){
      const auto end=remaining.find('&');const auto field=remaining.substr(0,end);const auto equal=field.find('=');
      if(equal!=std::string_view::npos&&magnetArgumentName(field.substr(0,equal))=="net"){
        auto value=magnetNetworkName(decode(field.substr(equal+1)));
        if(std::find(values.begin(),values.end(),value)==values.end()){values.push_back(std::move(value));}
      }
      if(end==std::string_view::npos){break;}remaining.remove_prefix(end+1);
    }
    if(!values.empty()){context=selection(values);}
  }
  auto result = parse(args.starts_with("magnet:?") ? args : "magnet:?" + args, std::move(destination), state == 3, network,context);
  require(result.hash == *parsedHash, Code::Conflict, "Pending full URI and original short hash disagree");
  if(other&&other->find(SubmittedUri)){
    const auto submitted=text(other->find(SubmittedUri));
    require(number(other->find(Version),-1)==1&&result.network==MagnetNetwork::I2p
        &&submitted.starts_with("magnet:?")&&submitted.size()<=MaximumUri&&!originalI2pNetwork(submitted)
        &&result.uri==submitted+"&net=I2P",Code::Conflict,"Conflicting reserved submitted magnet URI metadata");
  }
  result.forceStart = state == 1;
  result.timeoutMillis = number(node.find("timeout"), -1);
  require(result.timeoutMillis >= 1 && result.timeoutMillis <= 3600000, Code::Unsupported, "Pending timeout outside bounded owner range");
  if (node.find("added")) { result.addedMillis = number(node.find("added"), 0); }
  const auto* sources = node.find("sources");
  require(!sources || (sources->type == Node::Type::List && sources->children.size() <= 128), Code::InvalidFormat, "Invalid pending sources");
  if (sources) {
    for (const auto& source : sources->children) {
      require(source.type == Node::Type::Dictionary, Code::InvalidFormat, "Invalid original pending source");
      const auto p = number(source.find("port"), 0);
      require(p >= 1 && p <= 65535, Code::InvalidFormat, "Invalid original pending source port");
      require(!source.find("host"), Code::Unsupported, "Unresolved Java pending peer sources need hostname adapter");
      const auto bytes = text(source.find("address"));
      require(bytes.size() == 4 || bytes.size() == 16, Code::InvalidFormat, "Invalid original numeric source address");
      libtorrent::address address;
      if (bytes.size() == 4) {
        libtorrent::address_v4::bytes_type data{};
        std::copy(bytes.begin(), bytes.end(), data.begin()); address = libtorrent::address_v4(data);
      } else {
        libtorrent::address_v6::bytes_type data{};
        std::copy(bytes.begin(), bytes.end(), data.begin()); address = libtorrent::address_v6(data);
      }
      const libtorrent::tcp::endpoint endpoint(address, static_cast<unsigned short>(p));
      if (std::ranges::find(result.peers, endpoint) == result.peers.end()) { result.peers.push_back(endpoint); }
    }
  }
  auto checked = parameters(result, network);
  result.peers.assign(checked.peers.begin(), checked.peers.end());
  result.sourceEntry = raw(c.doc, node);
  return result;
}
PendingMagnet current(const Configuration& c, const PendingMagnet& expected, const NetworkPolicy& network) {
  const auto* map = active(c);
  const auto key = base32(expected.hash);
  const auto* value = map ? map->find(key) : nullptr;
  require(value && !expected.sourceEntry.empty() && raw(c.doc, *value) == expected.sourceEntry,
      Code::Conflict, "Pending magnet changed or was cancelled");
  return row(c, *value, key, network);
}
std::string entry(const PendingMagnet& intent,std::optional<std::string_view> submitted={}, const PendingRpcIdentity* rpc=nullptr) {
  require(intent.destination.has_value(), Code::Missing, "New pending magnet needs an explicit destination");
  std::string sources = "l";
  for (const auto& peer : intent.peers) {
    std::string address;
    if (peer.address().is_v4()) {
      const auto value = peer.address().to_v4().to_bytes(); address.assign(reinterpret_cast<const char*>(value.data()), value.size());
    } else {
      const auto value = peer.address().to_v6().to_bytes(); address.assign(reinterpret_cast<const char*>(value.data()), value.size());
    }
    sources += "d" + b("address") + b(address) + b("port") + integer(peer.port()) + 'e';
  }
  sources += 'e';
  const auto bytes = intent.hash.bytes();
  std::string result = "d" + b("hash") + b(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()))
      + b("args") + b(std::string_view(intent.uri).substr(8)) + b("sources") + sources
      + b("timeout") + integer(intent.timeoutMillis) + b("ss") + integer(intent.forceStart ? 1 : intent.stopped ? 3 : 2)
      + b("other_metadata") + "d" + b(Version) + integer(rpc && rpc->autoPause ? 2 : 1) + b(Destination) + b(pathToUtf8(*intent.destination));
  if(intent.network!=MagnetNetwork::Public){std::string networks="l";for(const auto& value:intent.networks){networks+=b(value);}result+=b(Networks)+networks+'e';}
  if (rpc) {
    result += b(RpcId) + integer(rpc->id) + b(RpcDirectory) + b(rpc->directory) + b(RpcName) + b(rpc->name);
    if (rpc->autoPause) { result += b(RpcPause) + integer(1); }
  }
  if(submitted){result+=b(SubmittedUri)+b(*submitted);}
  result+='e';
  if (intent.addedMillis) { result += b("added") + integer(*intent.addedMillis); }
  return result + 'e';
}
files::ProfileFileSnapshot readOwned(files::StateHandle root, const std::string& name, std::size_t maximum) {
  auto result = take(files::captureProfileFile(root, name, maximum));
  require(result.bytes.has_value(), Code::Missing, "Actual magnet metadata is missing");
  return result;
}
std::shared_ptr<libtorrent::torrent_info> metadata(const std::string& bytes) {
  libtorrent::error_code error;
  auto result = std::make_shared<libtorrent::torrent_info>(libtorrent::span<const char>(bytes.data(), bytes.size()), error, libtorrent::from_span);
  require(!error && result->is_valid() && result->num_files() <= 100000 && result->num_pieces() <= 1000000,
      Code::InvalidFormat, "Actual magnet metadata failed validation"); return result;
}
void matching(const PendingMagnet& pending, const libtorrent::torrent_info& info) {
  const auto actual = info.info_hashes();
  require((!pending.requested.has_v1() || (actual.has_v1() && actual.v1 == pending.requested.v1))
      && (!pending.requested.has_v2() || (actual.has_v2() && actual.v2 == pending.requested.v2)),
      Code::Conflict, "Actual metadata does not match every requested magnet hash");
}
} // namespace

std::string pendingMagnetKey(const core::TorrentHash& hash) { return base32(hash); }
std::expected<PendingMagnet, Error> parseMagnetIntent(std::string_view uri, const fs::path& destination,
    bool stopped, const NetworkPolicy& network,MagnetNetwork context) {
  try { return parse(uri, destination, stopped, network,context); }
  catch (const Failure& error) { return std::unexpected(error.error); }
  catch (const std::exception&) { return std::unexpected(Error{Code::Io, "Cannot prepare bounded magnet intent"}); }
}
std::expected<PendingMagnet,Error> inspectSourceBoundMagnet(std::string_view uri,const NetworkPolicy& policy,MagnetNetwork network){
  try{
    auto intent=parse(uri,std::nullopt,true,policy,network);
    require(network==MagnetNetwork::Public||(network==MagnetNetwork::I2p&&originalI2pNetwork(uri)),
        Code::Unsupported,"An I2P search magnet must explicitly select I2P in its original link");
    return intent;
  }
  catch(const Failure& error){return std::unexpected(error.error);}
  catch(const std::exception&){return std::unexpected(Error{Code::Io,"Cannot inspect bounded search magnet"});}
}
PendingMagnetCommitBoundary::PendingMagnetCommitBoundary(std::shared_ptr<const storage::ProfileLease> lease,
    std::uint64_t revision,MagnetNetwork network,std::stop_token query,std::stop_token receiver,std::stop_token dispatch)
    :lease_(std::move(lease)),revision_(revision),network_(network),query_(query),receiver_(receiver),dispatch_(dispatch){}
struct PendingMagnetCommitAccess {
  static MagnetNetwork network(const PendingMagnetCommitBoundary& boundary) noexcept {return boundary.network_;}
  static std::expected<void,Error> current(const PendingMagnetCommitBoundary& boundary,const storage::ProfileLease& lease){
    if(!boundary.lease_||!lease.sharesOwnership(*boundary.lease_)||lease.sourceRevision()!=boundary.revision_){return std::unexpected(Error{Code::Conflict,"Magnet source revision changed before pending publication"});}
    if(boundary.query_.stop_requested()||boundary.receiver_.stop_requested()||boundary.dispatch_.stop_requested()){return std::unexpected(Error{Code::Conflict,"Magnet request cancelled before pending publication"});}return {};
  }
};
namespace {
PendingMagnet queue(storage::ProfileLease& lease,const PendingMagnet& supplied,const NetworkPolicy& network,
    MagnetNetwork context,const PendingMagnetCommitBoundary* boundary,bool& publicationStarted, PendingRpcIdentity* rpc=nullptr){
    require(context==MagnetNetwork::PublicAndI2p||supplied.network==context,Code::Conflict,"Pending magnet network context changed");
    auto intent = parse(supplied.uri, supplied.destination, supplied.stopped, network,context);
    require(intent.network==supplied.network&&intent.networks==supplied.networks,Code::Conflict,"Pending supplied network differs from parsed context");
    std::optional<std::string> submitted;
    if(intent.network==MagnetNetwork::I2p&&!originalI2pNetwork(intent.uri)){
      submitted=intent.uri;
      // The original Java reader must see the same strict network policy.
      // Preserve the submitted bytes separately; validate the complete effective
      // query again so the suffix cannot exceed URI/field bounds.
      intent=parse(*submitted+"&net=I2P",intent.destination,intent.stopped,network,context);
    }
    require(supplied.timeoutMillis >= 1 && supplied.timeoutMillis <= 3600000,
        Code::Unsupported, "Unsupported pending timeout request");
    intent.forceStart = supplied.forceStart;
    if (intent.forceStart) { intent.stopped = false; }
    intent.timeoutMillis = supplied.timeoutMillis; intent.addedMillis = supplied.addedMillis;
    auto c = load(lease);
    require(recoveryEnabled(c), Code::Unsupported, "Original magnet recovery is disabled; use explicit ephemeral owner intent");
    const auto* map = active(c);
    const auto key = base32(intent.hash);
    require(!map || (!map->find(key) && map->children.size() / 2 < MaximumPending), Code::Conflict, "Magnet is already pending or pending limit reached");
    if (rpc) {
      require(c.file && (!map || map->children.empty()) && !intent.forceStart && (!rpc->autoPause || intent.stopped) && !rpc->name.empty() && rpc->name.size() <= MaximumUri + 64,
          Code::Conflict, "Select a single non-forced RPC magnet with a primary configuration");
      rpc->id = take(storage::prepareMagnetRpcIdentity(lease, c.doc, rpc->directory, intent.hash, rpc->id));
    }
    put(c.doc, Active, mapChange(c, key, entry(intent,submitted?std::optional<std::string_view>{*submitted}:std::nullopt,rpc)));
    if(boundary){take(PendingMagnetCommitAccess::current(*boundary,lease));}
    publicationStarted=true; // The synchronous save owns completion from here.
    save(c, lease);
    auto saved = load(lease); const auto* savedMap = active(saved);
    const auto* stored = savedMap ? savedMap->find(key) : nullptr;
    require(stored != nullptr, Code::Conflict, "Queued magnet disappeared before acknowledgement");
    return row(saved, *stored, key, network);
  }
} // namespace
std::expected<std::optional<PendingRpcIdentity>, Error> pendingRpcIdentity(const PendingMagnet& intent) {
  try {
    if (intent.sourceEntry.empty()) { return std::nullopt; }
    auto source = document(intent.sourceEntry);
    const auto* other = source.find("other_metadata");
    const auto pause = other && other->find(RpcPause);
    require(!pause || (other->find(RpcId) && other->find(Destination) && number(other->find(Version), -1) == 2 &&
        intent.stopped && number(other->find(RpcPause), 0) == 1),
        Code::InvalidFormat, "Invalid pending RPC magnet pause");
    if (!other || !other->find(RpcId)) { return std::nullopt; }
    PendingRpcIdentity rpc{number(other->find(RpcId), 0), text(other->find(RpcDirectory)), text(other->find(RpcName)), pause};
    require(intent.network == MagnetNetwork::Public && !intent.forceStart &&
        number(source.find("ss"), 0) == (intent.stopped ? 3 : 2) &&
        rpc.id > 0 && !rpc.name.empty() && rpc.name.size() <= MaximumUri + 64 &&
        storage::originalPluginBinding("xmwebui", rpc.directory).has_value(),
        Code::InvalidFormat, "Invalid pending RPC magnet");
    return rpc;
  } catch (const Failure& error) { return std::unexpected(error.error); }
}

std::expected<PendingMagnet, Error> queuePendingRpcMagnet(storage::ProfileLease& lease,
    const PendingMagnet& supplied, const NetworkPolicy& network, PendingRpcIdentity& rpc) {
  try {
    const auto access = take(lease.sourceAccess(true));
    bool started = false;
    return queue(lease, supplied, network, MagnetNetwork::Public, nullptr, started, &rpc);
  } catch (const Failure& error) { return std::unexpected(error.error); }
  catch (const std::exception&) { return std::unexpected(Error{Code::Io, "Reload the pending RPC magnet before retry"}); }
}

std::expected<PendingMagnet, Error> queuePendingMagnet(storage::ProfileLease& lease,
    const PendingMagnet& supplied,const NetworkPolicy& network,MagnetNetwork context){
  try{bool started=false;return queue(lease,supplied,network,context,nullptr,started);}
  catch(const Failure& error){return std::unexpected(error.error);}
  catch(const std::exception&){return std::unexpected(Error{Code::Io,"Pending magnet save may be indeterminate; reload before retry"});}
}
PendingMagnetCommitResult queueSourceBoundPendingMagnet(storage::ProfileLease& lease,
    const PendingMagnet& supplied,const NetworkPolicy& network,const PendingMagnetCommitBoundary& boundary){
  bool started=false;
  try{
    auto access=take(lease.sourceAccess());
    take(PendingMagnetCommitAccess::current(boundary,lease));take(storage::requireNoPendingSubscriptionAcquisition(lease));
    auto saved=queue(lease,supplied,network,PendingMagnetCommitAccess::network(boundary),&boundary,started);
    // No post-save source/cancel check: the original recovery row is durable.
    return {PendingMagnetCommitState::Committed,std::move(saved),std::nullopt};
  }catch(const Failure& error){return {started?PendingMagnetCommitState::Uncertain:PendingMagnetCommitState::Rejected,std::nullopt,error.error};}
  catch(const std::exception&){return {started?PendingMagnetCommitState::Uncertain:PendingMagnetCommitState::Rejected,std::nullopt,Error{Code::Io,"Source-bound magnet publication failed; review saved candidates before retry"}};}
}
std::expected<PendingMagnet, Error> attachPendingMagnetDestination(storage::ProfileLease& lease,
    const PendingMagnet& expected, const fs::path& destination, const NetworkPolicy& network,MagnetNetwork context) {
  try {
    require(context==MagnetNetwork::PublicAndI2p||expected.network==context,Code::Conflict,"Pending destination network context changed");
    pathShape(destination);
    auto c = load(lease);
    require(recoveryEnabled(c), Code::Unsupported, "Original magnet recovery is disabled");
    auto intent = current(c, expected, network);
    const bool normalize=intent.network==MagnetNetwork::I2p&&!originalI2pNetwork(intent.uri);
    if (intent.destination) {
      require(*intent.destination == destination, Code::Conflict, "Pending magnet already has a different destination");
      if(!normalize){return intent;} // Already original-compatible same-destination retry is read-only.
    }
    auto ownedRow = document(intent.sourceEntry);
    const auto* other = ownedRow.find("other_metadata");
    auto ownedOther = document(other ? raw(ownedRow, *other) : "de");
    require(!ownedOther.find(Version) || number(ownedOther.find(Version), -1) == 1,
        Code::Unsupported, "Unsupported native pending version");
    if(normalize){
      require(!ownedOther.find(SubmittedUri),Code::Conflict,"Reserved submitted magnet URI metadata is already present");
      const auto effective=parse(intent.uri+"&net=I2P",destination,intent.stopped,network,MagnetNetwork::I2p);
      put(ownedRow,"args",b(std::string_view(effective.uri).substr(8)));
      put(ownedOther,SubmittedUri,b(intent.uri));
    }
    put(ownedOther, Version, "i1e");
    put(ownedOther, Destination, b(pathToUtf8(destination)));
    put(ownedRow, "other_metadata", ownedOther.serialize());
    const auto key = base32(intent.hash);
    put(c.doc, Active, mapChange(c, key, ownedRow.serialize()));
    save(c, lease);
    auto saved = load(lease); const auto* map = active(saved);
    const auto* stored = map ? map->find(key) : nullptr;
    require(stored != nullptr, Code::Conflict, "Updated pending magnet disappeared before acknowledgement");
    auto result = row(saved, *stored, key, network);
    require(result.destination && *result.destination == destination, Code::Conflict, "Pending magnet destination changed before acknowledgement");
    return result;
  } catch (const Failure& error) { return std::unexpected(error.error); }
  catch (const std::exception&) { return std::unexpected(Error{Code::Io, "Pending destination save may be indeterminate; reload before retry"}); }
}
bool magnetMatchesOriginalTorrentIdentity(const PendingMagnet& magnet,
    const storage::OriginalTorrentIdentity& identity) noexcept {
  const auto matches=[&](const auto& hash){
    return storage::matchesOriginalTorrentKeyPrefix(identity,
        {reinterpret_cast<const std::byte*>(hash.data()),static_cast<std::size_t>(hash.size())});
  };
  return storage::matchesOriginalTorrentKeyPrefix(identity,magnet.hash.bytes())
      ||(magnet.requested.has_v1()&&matches(magnet.requested.v1))
      ||(magnet.requested.has_v2()&&matches(magnet.requested.v2));
}
std::expected<bool,Error> hasSavedPendingMagnetIdentity(const storage::ProfileLease& lease,
    const storage::OriginalTorrentIdentity& identity) {
  try{
    const auto saving=files::stateStampAt(lease.directoryHandle(),"biglybt.config.saving");
    require(saving&&!*saving,Code::Conflict,"Resolve configuration recovery before checking pending magnet ownership");
    const auto config=load(lease);
    const auto* map=active(config);
    if(!map){return false;}
    const NetworkPolicy unusedNetwork;
    for(std::size_t n=0;n<map->children.size();n+=2){
      const auto& row=map->children[n+1];
      require(row.type==Node::Type::Dictionary,Code::InvalidFormat,"Pending magnet row is not a map");
      const auto hash=core::TorrentHash::parse(text(row.find("hash")));
      require(hash&&hash->bytes().size()==20&&base32(*hash)==map->children[n].bytes,
          Code::InvalidFormat,"Original pending hash/key mismatch");
      auto args=text(row.find("args"));
      if(args.starts_with('?')){args.erase(args.begin());}
      const auto magnet=parse(args.starts_with("magnet:?")?args:"magnet:?"+args,{},false,unusedNetwork,
          MagnetNetwork::PublicAndI2p,true);
      require(magnet.hash==*hash,Code::Conflict,"Pending full URI and original short hash disagree");
      if(magnetMatchesOriginalTorrentIdentity(magnet,identity)){return true;}
    }
    return false;
  }catch(const Failure& error){return std::unexpected(error.error);}
  catch(const std::exception&){return std::unexpected(Error{Code::Io,"Cannot check saved pending magnet ownership"});}
}
bool pendingMagnetMapEmpty(const storage::ProfileLease& lease) noexcept {
  try {
    const auto config = load(lease);
    const auto* map = active(config);
    return !map || map->children.empty();
  } catch (...) { return false; }
}
std::expected<std::vector<PendingMagnet>, Error> readPendingMagnets(const storage::ProfileLease& lease,
    const NetworkPolicy& network,MagnetNetwork context) {
  try {
    auto c = load(lease);
    std::vector<PendingMagnet> result;
    if (!recoveryEnabled(c)) {
      if (const auto* map = active(c)) {
        for (std::size_t i = 1; i < map->children.size(); i += 2) {
          const auto* other = map->children[i].find("other_metadata");
          require(!other || !other->find(RpcId), Code::Conflict, "Enable recovery to finish pending RPC magnets");
        }
      }
      return result;
    }
    const auto* map = active(c); if (!map) { return result; }
    for (std::size_t n = 0; n < map->children.size(); n += 2) { auto value=row(c, map->children[n + 1], map->children[n].bytes, network);if(context==MagnetNetwork::PublicAndI2p||value.network==context){result.push_back(std::move(value));} }
    return result;
  } catch (const Failure& error) { return std::unexpected(error.error); }
  catch (const std::exception&) { return std::unexpected(Error{Code::Io, "Cannot load bounded original pending magnets"}); }
}
std::expected<PendingMagnet,Error> validatePendingMagnet(const storage::ProfileLease& lease,const PendingMagnet& expected,const NetworkPolicy& network){
  try{auto config=load(lease);auto value=current(config,expected,network);
    require(value.uri==expected.uri&&value.displayName==expected.displayName&&value.addedMillis==expected.addedMillis&&value.requested==expected.requested&&value.network==expected.network&&value.networks==expected.networks&&value.destination==expected.destination&&value.stopped==expected.stopped&&value.forceStart==expected.forceStart&&value.timeoutMillis==expected.timeoutMillis&&value.trackers==expected.trackers&&value.webSeeds==expected.webSeeds&&value.peers==expected.peers&&value.dhtNodes==expected.dhtNodes,Code::Conflict,"Pending typed values differ from actual original row");return value;
  }catch(const Failure& e){return std::unexpected(e.error);}catch(...){return std::unexpected(Error{Code::Io,"Cannot validate pending magnet source"});}
}
std::expected<void, Error> cancelPendingMagnet(storage::ProfileLease& lease, const PendingMagnet& expected) {
  try {
    auto c = load(lease); const auto* map = active(c);
    const auto key = base32(expected.hash); const auto* value = map ? map->find(key) : nullptr;
    require(value && !expected.sourceEntry.empty() && raw(c.doc, *value) == expected.sourceEntry,
        Code::Conflict, "Pending magnet changed before cancellation");
    put(c.doc, Active, mapChange(c, key, std::nullopt)); save(c, lease); return {};
  } catch (const Failure& error) { return std::unexpected(error.error); }
  catch (const std::exception&) { return std::unexpected(Error{Code::Io, "Pending cancellation may be indeterminate; reload before retry"}); }
}
std::expected<libtorrent::add_torrent_params, Error> metadataOnlyParameters(const PendingMagnet& supplied,
    const NetworkPolicy& network, const fs::path& ownedMetadataDirectory) {
  try {
    pathShape(ownedMetadataDirectory);
    auto intent = parse(supplied.uri, supplied.destination, supplied.stopped, network,supplied.network);
    require(intent.hash == supplied.hash && intent.requested == supplied.requested, Code::Conflict, "Magnet URI/hash identity was changed");
    // Preserve separately supplied actual Java numeric recovery hints, then
    // reapply the policy. No hostname lookup or new source is manufactured.
    intent.peers = supplied.peers;
    auto params = parameters(intent, network);
    params.save_path = pathToUtf8(ownedMetadataDirectory);
    // LT counts downloading_metadata as ready: stop_when_ready would pause
    // BEFORE BEP9 metadata requests. Payload remains disabled independently.
    params.flags &= ~(libtorrent::torrent_flags::paused | libtorrent::torrent_flags::auto_managed
        | libtorrent::torrent_flags::stop_when_ready);
    params.flags |= libtorrent::torrent_flags::upload_mode | libtorrent::torrent_flags::default_dont_download;
    return params;
  } catch (const Failure& error) { return std::unexpected(error.error); }
  catch (const std::exception&) { return std::unexpected(Error{Code::Io, "Cannot prepare metadata-only magnet parameters"}); }
}
std::expected<core::TorrentHash, Error> completePendingMagnet(storage::ProfileLease& lease,
    const PendingMagnet& expected, const fs::path& actualMetadata, const NetworkPolicy& network,bool* newlyImported,const MagnetCompletionHook& onFreshImport,std::optional<Error>* historyWarning) {
  if(newlyImported){*newlyImported=false;}
  if(historyWarning){historyWarning->reset();}
  try {
    // Own the callable and its fallback diagnostic BEFORE durable mutation.
    const auto completed=onFreshImport;
    std::optional<Error> hookFailure=Error{Code::Io,"Import saved; download-history completion hook failed"};
    auto c = load(lease); auto intent = current(c, expected, network);
    const auto rpc = take(pendingRpcIdentity(intent));
    if (rpc) {
      const auto profile = take(storage::readRpcProfileSnapshot(lease, rpc->directory));
      require(profile.nextId && *profile.nextId > rpc->id &&
          std::ranges::none_of(profile.identities, [&](const auto& row) { return row.id == rpc->id; }),
          Code::Conflict, "Resolve the pending RPC magnet identity before import");
    }
    require(intent.destination.has_value(), Code::Unsupported, "Recovered magnet needs an explicit destination");
    pathShape(actualMetadata);
    auto parent = directory(actualMetadata.parent_path());
    auto bytes = std::move(*readOwned(parent.get(), pathToUtf8(actualMetadata.filename()), MaximumMetadata).bytes);
    auto info = metadata(bytes); matching(intent, *info);
    require(intent.requested.has_v1() || !info->info_hashes().has_v1(), Code::Unsupported,
        "A v2-only magnet resolving hybrid metadata needs alternate-hybrid identity intake");
    auto doc = document(bytes, MaximumMetadata);
    const auto layout = storage::readOriginalLayout(lease,doc);
    require(layout.has_value() && !doc.find("info")->find("hash-override"), Code::InvalidFormat, "Unqualified actual magnet file layout");
    auto params = parameters(intent, network); params.ti = info;
    params.flags &= ~(libtorrent::torrent_flags::override_trackers | libtorrent::torrent_flags::override_web_seeds);
    if(intent.network==MagnetNetwork::Public){const auto accepted=applyTorrentNetworkPolicy(network,{},params);if(!accepted){policy(accepted.error());}}
    // Original metadata downloader uses TorrentUtils.getDecentralisedURL(hash)
    // when no tracker was supplied. This preserves DHT eligibility without
    // rewriting an explicit saved peer-source selection or enabling HTTP.
    if(intent.network!=MagnetNetwork::Public&&params.trackers.empty()){
      params.trackers.push_back("dht://"+intent.hash.hex()+".dht/announce");
    }
    std::string trackers = "l";
    for (const auto& tracker : params.trackers) { trackers += 'l' + b(tracker) + 'e'; }
    put(doc, "announce-list", trackers + 'e');
    if (!params.trackers.empty()) { put(doc, "announce", b(params.trackers.front())); }
    std::string seeds = "l";
    for (const auto& seed : params.url_seeds) { seeds += b(seed); }
    put(doc, "url-list", seeds + 'e');
    seeds = "l"; for (const auto& seed : params.http_seeds) { seeds += b(seed); }
    put(doc, "httpseeds", seeds + 'e');
    bytes = doc.serialize();
    const auto profile = profilePath(lease);
    const auto sourceName = "BiglyBTC.magnet-" + base32(intent.hash) + ".torrent";
    const auto root = lease.directoryHandle();
    auto previous = take(files::captureProfileFile(root, sourceName, MaximumMetadata));
    if (previous.bytes) {
      require(*previous.bytes == bytes, Code::Conflict, "Prior pending metadata conflicts; retained unchanged");
    } else {
      const auto staged = take(files::stageStateFile(root, sourceName, bytes, 0600));
      take(files::protectPrivateStateFile(staged.get()));
      take(files::syncStateFile(staged.get()));
      take(files::syncStateDirectory(root));
    }
    previous.releaseWitness();
    const auto published = take(files::readStateFile(root, "downloads.config", 64 * 1024 * 1024));
    bool already = false;
    if (published) {
      auto inventory = core::Document::parse(*published, storage::compatibleConfigLimits());
      const auto saved = inventory ? core::readLibrary(*inventory) : std::expected<core::LibrarySnapshot, core::LibraryError>{std::unexpected(core::LibraryError::Root)};
      require(saved && saved->issues.empty(), Code::InvalidFormat, "Invalid inventory during pending completion");
      for (const auto& item : saved->downloads) {
        if (!item.hash || *item.hash != intent.hash) { continue; }
        require(!already && item.saveDirectory == pathToUtf8(*intent.destination) && item.saveFile == layout->name
            && item.torrentFile == pathToUtf8(profile) + "/torrents/" + intent.hash.hex() + ".torrent",
            Code::Conflict, "Existing download differs from pending destination");
        auto archive = directory(profile / "torrents");
        auto existing = metadata(*readOwned(archive.get(), intent.hash.hex() + ".torrent", MaximumMetadata).bytes); matching(intent, *existing);
        auto activeDir = directory(profile / "active");
        const auto stateBytes = std::move(*readOwned(activeDir.get(), intent.hash.hex() + ".dat", 64 * 1024 * 1024).bytes);
        auto state=metadata(stateBytes);matching(intent,*state);
        if(intent.network!=MagnetNetwork::Public){
          auto savedState=document(stateBytes,64*1024*1024);const auto* attrs=savedState.find("attributes");const auto* selected=attrs?attrs->find("networks"):nullptr;
          require(selected&&selected->type==Node::Type::List,Code::Conflict,"Existing imported network selection is absent");
          std::vector<std::string> values;for(const auto& value:selected->children){values.push_back(text(&value));}
          require(selection(values)==intent.network,Code::Conflict,"Existing imported row has a different network selection");
        }
        already = true;
      }
    }
    if (!already) {
      if (rpc) { take(storage::checkMagnetRpcCompletion(lease, rpc->directory, intent.hash, rpc->id)); }
      storage::IntakeHistoryOutcome history;
      const auto importPaused = [&] {
        const auto names = take(storage::readOriginalFilenameContext(lease, true));
        const auto input = take(storage::inspectTorrentIntake(profile / sourceName, {}, names.conversions, names.decoderShowAll));
        require(input.hash() == intent.hash, Code::Conflict, "Magnet metadata changed before paused intake");
        std::vector<compat::FilePolicy> policies;
        for (const auto& file : input.layout().files) { policies.push_back({file.padding, 0}); }
        require(std::ranges::any_of(policies, [](const auto& file) { return !file.skipped; }),
            Code::Unsupported, "Paused magnet needs a payload file");
        // Journal the stopped download and its original PS_GENERAL pause together.
        return storage::importTorrentWithFileOptions(lease, input, *intent.destination, true, policies,
            nullptr, false, {}, {}, false, false, true, {}, {}, false, {},
            core::ExistingVerificationGoal::FullTorrent, core::TorrentAllocationMode::None,
            storage::TorrentIntakeNetwork::Public, completed ? &history : nullptr);
      };
      const auto imported = take(rpc && rpc->autoPause ? importPaused() : storage::importTorrent(lease, profile / sourceName,
          *intent.destination, intent.stopped, nullptr, intent.forceStart,
          intent.network==MagnetNetwork::I2p?storage::TorrentIntakeNetwork::I2p:intent.network==MagnetNetwork::PublicAndI2p?storage::TorrentIntakeNetwork::Mixed:storage::TorrentIntakeNetwork::Public,
          completed?&history:nullptr));
      require(imported == intent.hash, Code::Conflict, "Imported identity differs from pending request");
      if(completed){
        std::optional<Error> warning;
        try{warning=completed(std::move(history));if(warning&&warning->message.size()>512){warning->message.resize(512);}}
        catch(...){warning=std::move(hookFailure);}
        if(historyWarning){*historyWarning=std::move(warning);}
      }
      // The real sealed receipt is consumed before our later settings cleanup.
      // Hook failure MUST NOT throw across the already committed import.
    }
    if (rpc) {
      // All completion paths, including recovery of a committed import, must
      // publish the saved ID before dropping the temporary association.
      if (rpc->autoPause) {
        take(storage::allocateAutoPausedMagnetRpcIdentity(lease, rpc->directory, intent.hash, rpc->id));
      } else if (intent.stopped) {
        take(storage::allocateRpcIdentity(lease, rpc->directory, intent.hash, storage::RpcIdentityMember::Stopped));
      } else {
        take(storage::allocateWaitingMagnetRpcIdentity(lease, rpc->directory, intent.hash, rpc->id));
      }
    }
    take(cancelPendingMagnet(lease, intent));
    // Source is an owned recovery artifact; only remove exact matching bytes.
    auto artifact = readOwned(root, sourceName, MaximumMetadata);
    if (*artifact.bytes == bytes) {
      const auto stamp = *artifact.stamp;
      artifact.releaseWitness();
      take(files::retireStateFile(root, sourceName, stamp));
      take(files::syncStateDirectory(root));
    }
    if(newlyImported){*newlyImported=!already;}
    return intent.hash;
  } catch (const Failure& error) { return std::unexpected(error.error); }
  catch (const std::exception&) { return std::unexpected(Error{Code::Io, "Magnet completion may be indeterminate; recover intake and reload pending state"}); }
}
} // namespace biglybtc::engine
