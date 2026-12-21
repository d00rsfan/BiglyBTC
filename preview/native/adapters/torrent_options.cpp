// SPDX-License-Identifier: GPL-2.0-or-later
#include "torrent_options.hpp"
#include "torrent_state.hpp"
#include <algorithm>
#include <limits>
namespace biglybtc::storage {
namespace {
using core::Node;
auto fail(std::string message){return std::unexpected(Error{ErrorCode::Conflict,std::move(message)});}
std::expected<int,Error> number(const Node* node,int fallback=0){if(!node){return fallback;}if(node->type!=Node::Type::Integer||node->integer<0||node->integer>std::numeric_limits<int>::max()){return fail("Invalid original torrent option");}return int(node->integer);}
std::expected<core::Document,Error> dictionary(const Node* node){if(!node){return *core::Document::parse("de");}auto bytes=core::encodeValue(*node,compatibleConfigLimits());if(!bytes){return fail("Cannot encode original options");}auto doc=core::Document::parse(*bytes,compatibleConfigLimits());if(!doc||doc->root().type!=Node::Type::Dictionary){return fail("Original options are not a dictionary");}return std::move(*doc);}
const core::SavedDownload* target(const core::LibrarySnapshot& library,const core::TorrentHash& hash){const core::SavedDownload* selected=nullptr;for(const auto& row:library.downloads){if(row.hash&&*row.hash==hash){if(selected){return nullptr;}selected=&row;}}return selected;}
const Node& entry(const ConfigFile& file,const core::LibrarySnapshot& library,const core::SavedDownload& row){return library.legacyMap?file.document().root().children.at(row.sourceIndex*2+1):file.document().find("downloads")->children.at(row.sourceIndex);}
std::expected<TorrentStateFile, Error> editableAttributes(TorrentStateStore& store,
    const ProfileLease& lease, const core::TorrentHash& hash) {
  auto state = store.loadAttributes(lease, hash);
  if (!state || state->recoveredBackup()) { return fail("Resolve torrent state recovery first"); }
  // An attribute save retires this cache entry. Do not discard tracker
  // edits that have not yet been published to the primary metainfo.
  CachedTrackerFields cached;
  const auto view = store.readCachedView(lease, *state, &cached);
  if (!view || cached.unavailable ||
      ((cached.groupList || cached.primary) && view->serialize() != state->document().serialize())) {
    return fail("Resolve cached tracker changes before changing torrent options");
  }
  return state;
}
std::string integer(int value){return "i"+std::to_string(value)+"e";}
}
std::expected<OriginalTorrentOptions,Error> readOriginalTorrentOptions(const ProfileLease& lease,const core::TorrentHash& hash){
 auto config=ConfigFile::load(lease,"downloads.config");if(!config){return std::unexpected(config.error());}auto library=core::readLibrary(config->document());if(!library){return fail("Invalid original library");}const auto* row=target(*library,hash);if(!row){return fail("Ambiguous or absent torrent options identity");}
 OriginalTorrentOptions result;result.stopped=config->recoverySource()==RecoverySource::Primary && row->persistent && row->startup==core::StartupState::Stopped;const auto& saved=entry(*config,*library,*row);
 auto down=number(saved.find("maxdl")),up=number(saved.find("maxul"));if(!down||!up){return fail("Invalid original rate limits");}result.values[0]=*down;result.values[1]=*up;
 auto store=TorrentStateStore::open(lease);if(!store){return std::unexpected(store.error());}auto state=store->loadAttributes(lease,hash);if(!state){return std::unexpected(state.error());}
 const auto* attrs=state->document().find("attributes");const auto* params=attrs?attrs->find("parameters"):nullptr;
 if(params&&params->type!=Node::Type::Dictionary){return fail("Invalid original torrent parameters");}
 auto peers=number(params?params->find("max.peers"):nullptr),slots=number(params?params->find("max.uploads"):nullptr,4);if(!peers||!slots){return fail("Invalid original connection limits");}result.values[2]=*peers;result.values[3]=*slots;return result;
}
std::expected<void,Error> saveTorrentDiscovery(const ProfileLease& lease, const core::TorrentHash& hash,
    bool networks, const std::vector<std::string>& selection,
    const std::function<bool(const core::Document&, bool)>& eligible) {
  auto access = lease.sourceAccess(true);
  if (!access) { return std::unexpected(access.error()); }
  auto inventory = ConfigFile::load(lease, "downloads.config");
  if (!inventory || inventory->recoverySource() != RecoverySource::Primary) {
    return fail("Recover the primary inventory before changing discovery settings");
  }
  const auto savedLibrary = core::readLibrary(inventory->document());
  const auto* row = savedLibrary ? target(*savedLibrary, hash) : nullptr;
  if (!row || !row->persistent || row->startup != core::StartupState::Stopped || row->restoredError) {
    return fail("Select one stopped torrent without an error before changing discovery settings");
  }
  auto store = TorrentStateStore::open(lease);
  if (!store) { return std::unexpected(store.error()); }
  auto state = editableAttributes(*store, lease, hash);
  if (!state) { return std::unexpected(state.error()); }
  const auto* info = state->document().find("info");
  const auto* flag = info ? info->find("private") : nullptr;
  if (!info || info->type != Node::Type::Dictionary ||
      (flag && (flag->type != Node::Type::Integer || flag->integer != 0))) {
    return fail("Discovery changes require non-private torrent metadata");
  }
  auto attrs = dictionary(state->document().find("attributes"));
  if (!attrs) { return std::unexpected(attrs.error()); }
  // A preset must never introduce Public, erase an unknown route or
  // override denied sources. Leave the other list untouched.
  const auto* routes = attrs->find("networks");
  if (!routes || (routes->type != Node::Type::List || routes->children.empty() ||
      routes->children.size() > 2 || std::ranges::count_if(routes->children, [](const Node& value) {
        return value.type == Node::Type::Bytes && value.bytes == "Public";
      }) != 1 || std::ranges::any_of(routes->children, [](const Node& value) {
        return value.type != Node::Type::Bytes || (value.bytes != "Public" && value.bytes != "I2P");
      }))) { return fail("Preserving the saved network selection"); }
  using List = std::vector<std::string>;
  List saved = selection;
  if (networks) {
    if (selection != List{"Public"} && selection != List{"Public", "I2P"}) {
      return fail("Unsupported network preset");
    }
  } else {
    if (selection != List{"Tracker"} && selection != List{"Tracker", "PeerExchange"} &&
        selection != List{"Tracker", "PeerExchange", "DHT"}) { return fail("Unsupported peer source preset"); }
    const auto* denied = attrs->find("peersourcesdenied");
    if (denied && (denied->type != Node::Type::List || !denied->children.empty())) {
      return fail("Preserving restricted peer sources");
    }
    const auto* sources = attrs->find("peersources");
    if (sources && (sources->type != Node::Type::List || sources->children.size() > 16 ||
        std::ranges::any_of(sources->children, [](const Node& value) {
          return value.type != Node::Type::Bytes || (value.bytes != "Tracker" && value.bytes != "PeerExchange"
              && value.bytes != "DHT" && value.bytes != "Plugin" && value.bytes != "Incoming" && value.bytes != "HolePunch");
        }))) { return fail("Preserving unrecognized peer sources"); }
    if (sources) {
      for (const auto& source : sources->children) {
        if (source.bytes == "Incoming" || source.bytes == "Plugin" || source.bytes == "HolePunch") {
          if (std::ranges::find(saved, source.bytes) != saved.end()) { return fail("Duplicate peer source"); }
          saved.emplace_back(source.bytes);
        }
      }
    } else {
      auto config = ConfigFile::load(lease, "biglybt.config");
      if (!config && config.error().code != ErrorCode::Missing) { return std::unexpected(config.error()); }
      if (config && config->recoverySource() != RecoverySource::Primary) {
        return fail("Recover peer source defaults before changing discovery settings");
      }
      for (const auto* name : {"Plugin", "Incoming", "HolePunch"}) {
        const auto key = std::string("Peer Source Selection Default.") + name;
        const auto* value = config ? config->document().find(key) : nullptr;
        if (value && (value->type != Node::Type::Integer || (value->integer != 0 && value->integer != 1))) {
          return fail("Invalid peer source default");
        }
        if (!value || value->integer == 1) { saved.emplace_back(name); }
      }
    }
  }
  const bool requiresTracker = !networks && std::ranges::find(selection, "DHT") == selection.end();
  if (!eligible(state->document(), requiresTracker)) {
    return fail("Check the torrent identity and enabled trackers before changing discovery settings");
  }
  std::string list = "l";
  for (const auto& name : saved) { list += std::to_string(name.size()) + ":" + name; }
  if (!attrs->replaceValue(networks ? "networks" : "peersources", list + "e")) {
    return fail("Cannot change torrent discovery settings");
  }
  return store->saveAttributes(lease, *state, attrs->serialize());
}

std::expected<void,Error> saveOriginalTorrentOptions(const ProfileLease& lease,const core::TorrentHash& hash,bool rates,std::array<int,2> expected,std::array<int,2> desired){
 if(desired[0]<0||desired[1]<0||(!rates&&(desired[0]>65535||desired[1]>65535||desired[1]<2))){return fail("Unsupported torrent option value; upload slots must be at least two");}
 auto access=lease.sourceAccess(true);if(!access){return std::unexpected(access.error());}
 auto current=readOriginalTorrentOptions(lease,hash);if(!current){return std::unexpected(current.error());}if(!current->stopped){return fail("Stop the torrent before changing these options");}
 const int offset=rates?0:2;if(current->values[std::size_t(offset)]!=expected[0]||current->values[std::size_t(offset+1)]!=expected[1]){return fail("Torrent options changed since presentation; reload before applying");}
 if(expected==desired){return {};}
 if(rates){
  auto file=ConfigFile::load(lease,"downloads.config");if(!file){return std::unexpected(file.error());}auto library=core::readLibrary(file->document());if(!library){return fail("Invalid original library");}const auto* selected=target(*library,hash);if(!selected){return fail("Torrent no longer exists");}
  auto row=dictionary(&entry(*file,*library,*selected));if(!row||!row->replaceValue("maxdl",integer(desired[0]))||!row->replaceValue("maxul",integer(desired[1]))){return fail("Cannot update original rate limits");}
  if(library->legacyMap){if(!selected->legacyKey||!file->document().replaceValue(*selected->legacyKey,row->serialize())){return fail("Cannot update legacy torrent options");}}
  else{std::string list="l";const auto& rows=file->document().find("downloads")->children;for(std::size_t i=0;i<rows.size();++i){if(i==selected->sourceIndex){list+=row->serialize();}else{auto bytes=core::encodeValue(rows[i],compatibleConfigLimits());if(!bytes){return fail("Cannot preserve original library entry");}list+=*bytes;}}list+='e';if(!file->document().replaceValue("downloads",std::move(list))){return fail("Cannot update original library");}}
  return file->save(lease);
 }
 auto store=TorrentStateStore::open(lease);if(!store){return std::unexpected(store.error());}auto state=editableAttributes(*store,lease,hash);if(!state){return std::unexpected(state.error());}auto attrs=dictionary(state->document().find("attributes"));if(!attrs){return std::unexpected(attrs.error());}auto params=dictionary(attrs->find("parameters"));if(!params||!params->replaceValue("max.peers",integer(desired[0]))||!params->replaceValue("max.uploads",integer(desired[1]))||!attrs->replaceValue("parameters",params->serialize())){return fail("Cannot update original connection limits");}return store->saveAttributes(lease,*state,attrs->serialize());
}
}
