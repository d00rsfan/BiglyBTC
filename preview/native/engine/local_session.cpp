#include "original_filename_policy.hpp"
#include "original_storage_defaults.hpp"
#include "original_torrent_identity_lt.hpp"
#include "local_session.hpp"
#include "local_support.hpp"
#include "target_traffic.hpp"
#include "persistent_session_support.hpp"
#include "multifile_session.hpp"
#include "../platform/utf8_path.hpp"
#include "torrent_state.hpp"
#include "torrent_intake.hpp"
#include "biglybtc/file_policy.hpp"
#include "biglybtc/original_file_links.hpp"
#include "biglybtc/torrent_intake_options.hpp"
#include "biglybtc/torrent_layout.hpp"

#include <bit>
#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>
#ifndef _WIN32
#include <langinfo.h>
#endif
#include <stdexcept>
#include <thread>

namespace biglybtc::engine {
namespace detail {
namespace lt = libtorrent;
namespace fs = std::filesystem;
using core::Document;
using core::Node;
using storage::Error;
using storage::ErrorCode;
namespace fileio = storage::detail;
using platform::pathFromUtf8;
using platform::pathToUtf8;
using namespace std::chrono_literals;

void require(bool condition, std::string message, ErrorCode code) {
  if (!condition) { throw Failure{{code, std::move(message)}}; }
}
void done(std::expected<void, Error> result) {
  if (!result) { throw Failure{result.error()}; }
}
std::string encoded(const Node& node) {
  auto value = core::encodeValue(node, storage::compatibleConfigLimits());
  require(value.has_value(), "State value exceeds encoding limits", ErrorCode::InvalidFormat);
  return std::move(*value);
}
Document dictionary(const Node* node) {
  auto value = Document::parse(node ? encoded(*node) : "de", storage::compatibleConfigLimits());
  require(value && value->root().type == Node::Type::Dictionary, "Invalid dictionary section", ErrorCode::InvalidFormat);
  return std::move(*value);
}
void put(Document& document, std::string_view key, std::string value) {
  require(document.replaceValue(key, std::move(value)).has_value(), "State edit exceeds limits", ErrorCode::InvalidFormat);
}
std::string stringValue(std::string_view value) { return std::to_string(value.size()) + ':' + std::string(value); }
std::string text(const Node* node) {
  require(node && node->type == Node::Type::Bytes && node->bytes.find('\0') == std::string_view::npos,
      "Invalid saved path or attribute", ErrorCode::InvalidFormat);
  return std::string(node->bytes);
}
std::int64_t integer(const Node* node, std::int64_t fallback) {
  if (!node) { return fallback; }
  require(node->type == Node::Type::Integer, "Invalid integer attribute", ErrorCode::InvalidFormat);
  return node->integer;
}
void observe(const LocalOptions& options, LocalStage stage) {
  if (options.observer) { options.observer(stage); }
}
StateDescriptor directory(const fs::path& path) {
  require(path.is_absolute() && path.lexically_normal() == path, "Payload directory must be absolute and normalized");
  auto opened = fileio::openStatePathDirectory(path);
  require(opened.has_value(), "Payload directory contains an inaccessible or symbolic component", ErrorCode::UnsafePath);
  return std::move(*opened);
}

bool samePayload(const StateStamp& left, const StateStamp& right) noexcept {
  return left.regular && right.regular && fileio::sameStateIdentity(left, right);
}

OriginalPayloadDescriptor openCheckedPayload(StateHandle parent, const fs::path& leaf,
    const StateStamp& expected) {
  require(expected.regular && expected.owned && expected.links >= 1 && expected.links <= 2,
      "Original payload must be an owned regular file", ErrorCode::UnsafePath);
  auto file = take(fileio::openOriginalPayloadAt(parent, leaf, fileio::OriginalPayloadAccess::ReadWrite,
      static_cast<unsigned>(expected.links), true));
  const auto opened = fileio::stateStamp(file.get());
  require(opened && samePayload(expected, *opened) && opened->owned && opened->links == expected.links,
      "Original payload identity or links changed while opening", ErrorCode::Conflict);
  return file;
}

void requireUtf8Filesystem(const fs::path& path) {
#ifdef _WIN32
  (void)path; // Win32 paths are UTF-16 and libtorrent paths are explicitly UTF-8.
#else
  const auto bytes = path.native();
  if (std::ranges::none_of(bytes, [](unsigned char value) { return value >= 128; })) { return; }
  std::string encoding(::nl_langinfo(CODESET));
  std::erase_if(encoding, [](unsigned char value) { return value == '-' || value == '_'; });
  std::ranges::transform(encoding, encoding.begin(), [](unsigned char value) {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value + 32) : static_cast<char>(value);
  });
  require(encoding == "utf8", "These files require a UTF8 filesystem character locale");
#endif
}
SavedPolicy readPolicy(const Node& entry, std::size_t files) {
  const auto original = compat::originalFilePolicy(entry, files);
  require(original.has_value(), original ? "" : original.error().message, ErrorCode::InvalidFormat);
  auto priorities = compat::linearPriorityRanks(*original);
  require(priorities.has_value(), priorities ? "" : priorities.error().message);
  auto limit = [&](std::string_view key) {
    const auto value = integer(entry.find(key));
    require(value >= 0 && value <= std::numeric_limits<int>::max(), "Disabled or invalid per-torrent rate limit requires its policy adapter");
    return value == 0 ? -1 : static_cast<int>(value);
  };
  return {std::move(*priorities), limit("maxdl"), limit("maxul")};
}

struct Mapping { fs::path parent; std::string base; std::string actual; std::string suffix; };
constexpr std::string_view intentKey = "BiglyBTC.completion";
struct CompletionIntent {
  std::string source;
  std::string target;
  std::uint64_t device;
  std::uint64_t inode;
};
bool basename(const std::string& value) {
  return !value.empty() && value != "." && value != ".."
      && pathToUtf8(pathFromUtf8(value).filename()) == value && value.find('\n') == std::string::npos;
}
std::optional<CompletionIntent> completionIntent(const Node& attributes) {
  const auto* value = attributes.find(intentKey);
  if (!value) { return std::nullopt; }
  require(value->type == Node::Type::Dictionary, "Invalid native completion intent", ErrorCode::InvalidFormat);
  if (value->children.empty()) { return std::nullopt; }
  require(integer(value->find("version")) == 1, "Unknown native completion intent version");
  CompletionIntent result{text(value->find("source")), text(value->find("target")),
      static_cast<std::uint64_t>(integer(value->find("device"), -1)),
      static_cast<std::uint64_t>(integer(value->find("inode"), -1))};
  require(basename(result.source) && basename(result.target) && result.source != result.target
      && result.device <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
      && result.inode <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()),
      "Unsafe native completion intent", ErrorCode::InvalidFormat);
  return result;
}
void saveIntent(storage::TorrentStateFile& state, const storage::TorrentStateStore& store,
    const storage::ProfileLease& lease, const std::optional<CompletionIntent>& intent) {
  auto attributes = dictionary(state.document().find("attributes"));
  auto value = dictionary(nullptr);
  if (intent) {
    put(value, "version", "i1e");
    put(value, "source", stringValue(intent->source));
    put(value, "target", stringValue(intent->target));
    put(value, "device", "i" + std::to_string(intent->device) + "e");
    put(value, "inode", "i" + std::to_string(intent->inode) + "e");
  }
  put(attributes, intentKey, value.serialize());
  done(state.replaceSection("attributes", attributes.serialize()));
  done(store.save(lease, state));
}
Mapping mapping(const core::SavedDownload& saved, const Node& attributes) {
  require(!saved.legacySavePath && saved.saveFile.has_value(), "Legacy paths need their original mapping adapter");
  Mapping result{pathFromUtf8(saved.saveDirectory), *saved.saveFile, *saved.saveFile, {}};
  require(!result.base.empty() && basename(result.base)
      && result.base != "." && result.base != ".." && result.base.find('\n') == std::string::npos,
      "Invalid single-file basename", ErrorCode::UnsafePath);
  const auto* stores = attributes.find("storetypes");
  require(stores && stores->type == Node::Type::List && stores->children.size() == 1
      && text(&stores->children[0]) == "L", "Only original linear storage is qualified in this runner");
  const auto* networks = attributes.find("networks");
  require(networks && networks->type == Node::Type::List && networks->children.size() == 1
      && text(&networks->children[0]) == "Public", "Private or mixed networks require their isolated adapter");
  require(!attributes.find("filelinks") && integer(attributes.find("skipfss")) == 0,
      "Legacy links or skipped-file policy need their original adapter");
  if (const auto* prefix = attributes.find("dnd_pfx")) {
    require(text(prefix).empty(), "Skipped-file prefixes require their original adapter");
  }
  if (const auto* suffix = attributes.find("incompfilesuffix")) { result.suffix = text(suffix); }
  if (const auto* links = attributes.find("filelinks2")) {
    require(links->type == Node::Type::List && links->children.size() <= 1, "Multiple file links require full mapping support");
    for (const auto& link : links->children) {
      auto value = text(&link);
      const auto first = value.find('\n');
      const auto second = value.find('\n', first == std::string::npos ? first : first + 1);
      require(first != std::string::npos && second != std::string::npos && value.substr(0, first) == "0"
          && value.find('\n', second + 1) == std::string::npos, "Unsupported original file-link entry");
      const auto source = value.substr(first + 1, second - first - 1);
      require(source.empty() || pathFromUtf8(source) == result.parent / pathFromUtf8(result.base), "File-link source differs from original save location");
      const auto target = pathFromUtf8(value.substr(second + 1));
      require(target.is_absolute() && target.parent_path() == result.parent && target.filename() != "."
          && target.filename() != ".." && !target.filename().empty(), "External file links need their qualified adapter");
      result.actual = pathToUtf8(target.filename());
    }
  }
  return result;
}

lt::settings_pack settings() {
  lt::settings_pack result;
  result.set_str(lt::settings_pack::listen_interfaces, "127.0.0.1:0");
  result.set_str(lt::settings_pack::outgoing_interfaces, "127.0.0.1");
  result.set_str(lt::settings_pack::dht_bootstrap_nodes, "");
  for (auto key : {lt::settings_pack::enable_dht, lt::settings_pack::enable_lsd,
      lt::settings_pack::enable_upnp, lt::settings_pack::enable_natpmp,
      lt::settings_pack::enable_outgoing_utp, lt::settings_pack::enable_incoming_utp}) { result.set_bool(key, false); }
  result.set_int(lt::settings_pack::alert_mask, static_cast<int>(lt::alert_category::error
      | lt::alert_category::status | lt::alert_category::storage));
  return result;
}
void errors(const std::vector<lt::alert*>& pending) {
  require(pending.size() <= 4096, "Engine alert bound exceeded", ErrorCode::Io);
  for (auto* alert : pending) {
    if (lt::alert_cast<lt::file_error_alert>(alert) || lt::alert_cast<lt::torrent_error_alert>(alert)
        || lt::alert_cast<lt::listen_failed_alert>(alert) || lt::alert_cast<lt::save_resume_data_failed_alert>(alert)) {
      throw Failure{{ErrorCode::Io, alert->message()}};
    }
  }
}

std::shared_ptr<lt::torrent_info> metadata(const storage::TorrentStateFile& state, bool localOnly = true,
    bool metadataDownload = false) {
  const auto bytes = state.document().serialize();
  lt::error_code error;
  auto info = std::make_shared<lt::torrent_info>(lt::span<const char>(bytes.data(), bytes.size()), error, lt::from_span);
  require(!error, "Original state metadata rejected by engine: " + error.message(), ErrorCode::InvalidFormat);
  require(info->num_files() <= 100000 && info->num_pieces() <= 1000000,
      "Metadata exceeds the bounded file/piece query limits", ErrorCode::InvalidFormat);
  const auto* originalInfo = state.document().find("info");
  if (localOnly) {
    require(info->num_files() == 1 && info->num_pieces() > 0 && originalInfo && !originalInfo->find("files"),
        "Multifile metadata needs full file policy support");
    require(info->web_seeds().empty(), "Web seeds require their qualified privacy and request adapter");
  }
  const auto key = state.hash().bytes();
  const auto* overrideHash = originalInfo ? originalInfo->find("hash-override") : nullptr;
  if (overrideHash) {
    require(!localOnly && metadataDownload, "Only saved metadata downloads can use a hash override", ErrorCode::InvalidFormat);
    require(overrideHash->type == Node::Type::Bytes && overrideHash->bytes.size() == key.size() &&
        std::memcmp(key.data(), overrideHash->bytes.data(), key.size()) == 0,
        "Original metadata-download hash override differs from the selected torrent", ErrorCode::InvalidFormat);
  } else if (!localOnly && info->info_hashes().has_v2()) {
    const auto identity = take(storage::originalTorrentIdentityFromLibtorrent(state.document(), *info));
    done(storage::validateOriginalTorrentKey(identity, state.hash(), true));
  } else {
    const auto hashes = info->info_hashes();
    const char* expected = hashes.has_v1() ? hashes.v1.data() : hashes.v2.data();
    require((key.size() == 20 || (!hashes.has_v1() && key.size() == 32))
        && std::memcmp(key.data(), expected, key.size()) == 0, "Original state hash and inventory disagree", ErrorCode::InvalidFormat);
  }
  info->clear_trackers();
  return info;
}

void completeState(storage::TorrentStateFile& state, int pieces, std::int64_t size,
    const Mapping& files, const std::string& completed) {
  auto resume = dictionary(state.document().find("resume"));
  auto data = dictionary(resume.find("data"));
  put(data, "resume data", stringValue(std::string(static_cast<std::size_t>(pieces), '\1')));
  put(data, "blocks", "de");
  put(data, "valid", "i1e");
  put(resume, "data", data.serialize());
  done(state.replaceSection("resume", resume.serialize()));
  auto attributes = dictionary(state.document().find("attributes"));
  put(attributes, "resumecomplete", "i2e");
  auto downloaded = dictionary(attributes.find("filedownloaded"));
  put(downloaded, "downloaded", "li" + std::to_string(size) + "ee");
  put(attributes, "filedownloaded", downloaded.serialize());
  if (completed == files.base) { put(attributes, "filelinks2", "le"); }
  else {
    const auto link = "0\n" + pathToUtf8(files.parent / pathFromUtf8(files.base)) + '\n' + pathToUtf8(files.parent / pathFromUtf8(completed));
    put(attributes, "filelinks2", "l" + stringValue(link) + "e");
  }
  done(state.replaceSection("attributes", attributes.serialize()));
}

LocalReport run(const storage::ProfileLease& lease, const LocalOptions& options, PersistentSession* owner = nullptr) {
  require(options.peerPort != 0 && options.timeout > 0s && options.timeout <= 180s, "Invalid owned-loopback options");
  require(!options.stop.stop_requested(), "Local session cancelled", ErrorCode::Cancelled);
  auto namedProfile = directory(options.profile);
  require(lease.valid(), "Held lease differs from the requested profile", ErrorCode::UnsafePath);
  const auto named = fileio::stateStamp(namedProfile.get());
  const auto held = fileio::stateStamp(lease.directoryHandle());
  require(named && held && named->directory && held->directory && fileio::sameStateIdentity(*named, *held),
      "Held lease differs from the requested profile", ErrorCode::UnsafePath);
  auto inventory = take(storage::ConfigFile::load(lease, "downloads.config"));
  auto library = core::readLibrary(inventory.document());
  require(library && library->issues.empty() && !library->legacyMap, "Invalid or unsupported saved inventory", ErrorCode::InvalidFormat);
  const core::SavedDownload* selected = nullptr;
  for (const auto& item : library->downloads) {
    if (item.hash && *item.hash == options.hash) {
      require(!selected, "Duplicate saved torrent identity", ErrorCode::InvalidFormat);
      selected = &item;
    }
  }
  require(selected && selected->persistent
      && selected->startup != core::StartupState::Stopped, "Torrent is missing, stopped or requires pending file policy");
  require(std::ranges::none_of(library->paused, [&](const auto& item) { return item.hash == options.hash; }), "Saved pause owner must be honored");
  const auto* entries = inventory.document().find("downloads");
  require(entries && entries->type == Node::Type::List, "Legacy inventory requires its update adapter");
  auto selectedEntry = dictionary(&entries->children.at(selected->sourceIndex));
  auto store = take(storage::TorrentStateStore::open(lease));
  auto original = take(store.load(lease, options.hash));
  auto info = metadata(original, false);
  require(info->num_pieces() > 0 && info->web_seeds().empty(), "Empty torrents or web seeds need their qualified adapter");
  const auto policy = readPolicy(selectedEntry.root(), static_cast<std::size_t>(info->num_files()));
  if (info->num_files() != 1 || original.document().find("info")->find("files")
      || std::filesystem::path(info->files().file_path(lt::file_index_t{0})).has_parent_path()) {
    return take(continueMultifile(lease, options, *selected, inventory, store, original, info, policy, owner));
  }
  auto initialAttributes = dictionary(original.document().find("attributes"));
  auto files = mapping(*selected, initialAttributes.root());
  // Take cache ownership before reading authoritative attributes or touching data.
  auto state = take(store.beginUpdate(lease, options.hash));
  auto attributes = dictionary(state.document().find("attributes"));
  files = mapping(*selected, attributes.root());
  requireUtf8Filesystem(files.parent / pathFromUtf8(files.actual));
  auto intent = completionIntent(attributes.root());
  require(files.parent == options.profile.parent_path() / "payload",
      "Experimental local runner requires its generated sibling payload directory", ErrorCode::UnsafePath);
  observe(options, LocalStage::StatePrepared);
  require(!options.stop.stop_requested(), "Local session cancelled", ErrorCode::Cancelled);
  auto parent = directory(files.parent);
  const auto leaf = pathFromUtf8(files.actual);
  const auto witness = take(fileio::openStateWitness(parent.get(), leaf));
  const auto initial = take(fileio::stateStamp(witness.get()));
  require(initial.regular && initial.owned && initial.links >= 1 && initial.links <= 2,
      "Original payload must be an owned regular file", ErrorCode::UnsafePath);
  if (intent) {
    require((files.actual == intent->source || files.actual == intent->target)
        && intent->device == initial.device && intent->inode == initial.inode,
        "Completion intent differs from the current payload", ErrorCode::Conflict);
  }
  if (initial.links == 2) {
    const auto alias = intent ? (files.actual == intent->source ? intent->target : intent->source)
        : files.actual == files.base ? files.base + files.suffix : files.base;
    const auto other = fileio::stateStampAt(parent.get(), pathFromUtf8(alias));
    require(alias != files.actual && other && *other && samePayload(initial, **other),
        "Unrecognized payload hard link", ErrorCode::UnsafePath);
  }
  auto payload = openCheckedPayload(parent.get(), leaf, initial);
#ifdef _WIN32
  // Keep the identity witness while libtorrent opens its own writable stream.
  payload.reset();
#endif
  LocalReport report{0, 0, info->total_size(), {}};
  if (owner) {
    PersistentOperation operation(*owner, lease, options);
    lt::add_torrent_params parameters;
    parameters.download_limit = policy.downloadLimit;
    parameters.upload_limit = policy.uploadLimit;
    for (auto priority : policy.priorities) { parameters.file_priorities.push_back(lt::download_priority_t{priority}); }
    parameters.ti = info;
    parameters.save_path = pathToUtf8(files.parent);
    parameters.renamed_files[lt::file_index_t{0}] = files.actual;
    parameters.flags &= ~lt::torrent_flags::paused;
    parameters.flags &= ~lt::torrent_flags::auto_managed;
    parameters.flags |= lt::torrent_flags::disable_dht | lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_pex;
    auto handle = operation.add(std::move(parameters));
    auto nextProgress = std::chrono::steady_clock::time_point::min();
    auto publish = [&](const lt::torrent_status& status, LocalProgress::Phase phase, bool force = false) {
      const auto now = std::chrono::steady_clock::now();
      if (!options.progress || (!force && now < nextProgress)) { return; }
      options.progress({phase, status.total_done, status.download_payload_rate, status.upload_payload_rate,
          status.num_pieces, info->num_pieces(), targetTraffic(options.hash, status)});
      nextProgress = now + 200ms;
    };
    operation.wait(options, [&](const auto&) {
      const auto status = handle.status();
      publish(status, LocalProgress::Phase::Checking);
      return status.state != lt::torrent_status::checking_files && status.state != lt::torrent_status::checking_resume_data;
    });
    report.reusedPieces = handle.status().num_pieces;
    observe(options, LocalStage::Checked);
    require(!options.stop.stop_requested(), "Local session cancelled", ErrorCode::Cancelled);
    handle.connect_peer({lt::make_address("127.0.0.1"), options.peerPort});
    operation.wait(options, [&](const auto&) {
      const auto status = handle.status();
      publish(status, LocalProgress::Phase::Downloading);
      return status.is_seeding;
    });
    report.received = handle.status().total_payload_download;
    publish(handle.status(), LocalProgress::Phase::Flushing, true);
    operation.request(); // A fresh observation may arrive during the existing flush wait.
    handle.pause();
    handle.save_resume_data(lt::torrent_handle::flush_disk_cache);
    operation.wait(options, [&](const auto& pending) { return operation.flushed(pending); });
    operation.retire(); // Required BEFORE the unchanged payload/state publication.
  } else {
    lt::session session(settings());
    SessionStatisticsSampler statistics(session, options);
    lt::add_torrent_params parameters;
    parameters.download_limit = policy.downloadLimit;
    parameters.upload_limit = policy.uploadLimit;
    for (auto priority : policy.priorities) { parameters.file_priorities.push_back(lt::download_priority_t{priority}); }
    parameters.ti = info;
    parameters.save_path = pathToUtf8(files.parent);
    parameters.renamed_files[lt::file_index_t{0}] = files.actual;
    parameters.flags &= ~lt::torrent_flags::paused;
    parameters.flags &= ~lt::torrent_flags::auto_managed;
    parameters.flags |= lt::torrent_flags::disable_dht | lt::torrent_flags::disable_lsd | lt::torrent_flags::disable_pex;
    lt::error_code error;
    auto handle = session.add_torrent(parameters, error);
    require(!error && handle.is_valid(), "Cannot start original payload: " + error.message(), ErrorCode::Io);
    auto nextProgress = std::chrono::steady_clock::time_point::min();
    auto publish = [&](const lt::torrent_status& status, LocalProgress::Phase phase, bool force = false) {
      const auto now = std::chrono::steady_clock::now();
      if (!options.progress || (!force && now < nextProgress)) { return; }
      options.progress({phase, status.total_done, status.download_payload_rate, status.upload_payload_rate,
          status.num_pieces, info->num_pieces(), targetTraffic(options.hash, status)});
      nextProgress = now + 200ms;
    };
    wait(session, options, [&](const auto&) {
      const auto status = handle.status();
      publish(status, LocalProgress::Phase::Checking);
      return status.state != lt::torrent_status::checking_files && status.state != lt::torrent_status::checking_resume_data;
    }, &statistics);
    report.reusedPieces = handle.status().num_pieces;
    observe(options, LocalStage::Checked);
    require(!options.stop.stop_requested(), "Local session cancelled", ErrorCode::Cancelled);
    handle.connect_peer({lt::make_address("127.0.0.1"), options.peerPort});
    wait(session, options, [&](const auto&) {
      const auto status = handle.status();
      publish(status, LocalProgress::Phase::Downloading);
      return status.is_seeding;
    }, &statistics);
    report.received = handle.status().total_payload_download;
    publish(handle.status(), LocalProgress::Phase::Flushing, true);
    statistics.request(); // A fresh observation may arrive during the existing flush wait.
    handle.pause();
    handle.save_resume_data(lt::torrent_handle::flush_disk_cache);
    wait(session, options, [&](const auto& pending) {
      return std::ranges::any_of(pending, [](auto* alert) { return lt::alert_cast<lt::save_resume_data_alert>(alert) != nullptr; });
    }, &statistics);
  } // All engine storage/threads close before publishing Java completion flags.
  const auto current = take(fileio::stateStampAt(parent.get(), leaf));
  const auto stillHeld = fileio::stateStamp(witness.get());
  require(current && stillHeld && samePayload(initial, *current) && samePayload(initial, *stillHeld)
      && current->links == initial.links && current->size == report.bytes,
      "Payload identity or size changed during transfer", ErrorCode::Conflict);
#ifdef _WIN32
  payload = openCheckedPayload(parent.get(), leaf, *current);
#endif
  done(fileio::syncStateFile(payload.get()));
  observe(options, LocalStage::Flushed);
  auto completed = files.actual;
  bool linked = false;
  if (!intent && !files.suffix.empty() && completed.size() > files.suffix.size() && completed.ends_with(files.suffix)) {
    const auto candidate = completed.substr(0, completed.size() - files.suffix.size());
    require(basename(candidate), "Invalid completed filename", ErrorCode::UnsafePath);
    require(initial.device <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
        && initial.inode <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()),
        "Payload identity exceeds compatible intent limits");
    intent = CompletionIntent{files.actual, candidate, initial.device, initial.inode};
    saveIntent(state, store, lease, intent);
  }
  if (intent) {
    // Keep the old name alive until both Java state copies reference the new one.
    // A crash at any boundary leaves a readable name for either metadata view.
    if (files.actual == intent->target) {
      completed = intent->target;
      linked = true;
    } else {
      const auto target = pathFromUtf8(intent->target);
      const auto published = fileio::linkPayloadName(parent.get(), payload.get(), leaf, target);
      if (published) {
        completed = intent->target;
        linked = true;
        done(fileio::syncStateDirectory(parent.get()));
      } else if (published.error().code == ErrorCode::Conflict) {
        const auto other = fileio::stateStampAt(parent.get(), target);
        if (other && *other && samePayload(initial, **other)) {
          completed = intent->target;
          linked = true;
        }
        // Original Java retains the incomplete name when another target exists.
      } else {
        throw Failure{{ErrorCode::Io, "Cannot prepare completion rename; original filename retained"}};
      }
    }
    if (!linked) { saveIntent(state, store, lease, std::nullopt); intent.reset(); }
  }
  observe(options, LocalStage::CompletionLinked);
  completeState(state, info->num_pieces(), report.bytes, files, completed);
  done(store.save(lease, state));
  observe(options, LocalStage::CompletionSaved);
  // Do not reset user queue/force/position/policy fields or received counters.
  const auto previous = integer(selectedEntry.find("downloaded"));
  require(previous >= 0 && report.received <= std::numeric_limits<std::int64_t>::max() - previous,
      "Saved transfer counter overflows", ErrorCode::InvalidFormat);
  put(selectedEntry, "downloaded", "i" + std::to_string(previous + report.received) + "e");
  put(selectedEntry, "completedbytes", "i" + std::to_string(report.bytes) + "e");
  put(selectedEntry, "allocated", "i1e");
  std::string updated = "l";
  for (std::size_t index = 0; index < entries->children.size(); ++index) {
    updated += index == selected->sourceIndex ? selectedEntry.serialize() : encoded(entries->children[index]);
  }
  updated += 'e';
  put(inventory.document(), "downloads", std::move(updated));
  done(inventory.save(lease));
  observe(options, LocalStage::InventorySaved);
  if (linked) {
    const auto source = pathFromUtf8(intent->source);
    const auto alias = take(fileio::stateStampAt(parent.get(), source));
    if (alias) {
      require(alias->device == intent->device && alias->inode == intent->inode && alias->regular,
          "Completion alias changed; retained without deleting", ErrorCode::Conflict);
      done(fileio::removePayloadName(parent.get(), source, *alias));
    }
    done(fileio::syncStateDirectory(parent.get()));
    saveIntent(state, store, lease, std::nullopt);
  }
  report.payload = files.parent / pathFromUtf8(completed);
  return report;
}
} // namespace detail

using namespace detail;

std::expected<LocalReport, Error> continueLocal(const LocalOptions& options) {
  try {
    require(!options.stop.stop_requested(), "Local session cancelled", ErrorCode::Cancelled);
    auto lease = take(storage::ProfileLease::acquire(options.profile));
    return run(lease, options);
  }
  catch (const Failure& failure) { return std::unexpected(failure.error); }
  catch (const std::exception& failure) { return std::unexpected(Error{ErrorCode::Io, failure.what()}); }
}

std::expected<LocalReport, Error> continueLocal(const storage::ProfileLease& lease, const LocalOptions& options) {
  try { return run(lease, options); }
  catch (const Failure& failure) { return std::unexpected(failure.error); }
  catch (const std::exception& failure) { return std::unexpected(Error{ErrorCode::Io, failure.what()}); }
}

std::expected<LocalReport, Error> continueLocal(PersistentSession& owner,
    const storage::ProfileLease& lease, const LocalOptions& options) {
  try {
    PersistentCall call(owner, lease);
    return run(lease, options, &owner);
  }
  catch (const Failure& failure) { return std::unexpected(failure.error); }
  catch (const std::exception& failure) { return std::unexpected(Error{ErrorCode::Io, failure.what()}); }
}

static bool permitsMainlineHistory(const storage::ProfileLease& lease, const core::Document& source,
    const Node* attributes, bool defaultPluginPeers) {
  if (!uniqueMainlineDictionary(source.root())) { return false; }
  if (const auto* az = source.find("azureus_properties")) {
    if (!uniqueMainlineDictionary(*az)) { return false; }
    const auto* backup = az->find("dht_backup_enable");
    if (backup && (backup->type != Node::Type::Integer || backup->integer != 1)) { return false; }
  }
  const auto* networks = attributes ? attributes->find("networks") : nullptr;
  const auto* peers = attributes ? attributes->find("peersources") : nullptr;
  const auto* denied = attributes ? attributes->find("peersourcesdenied") : nullptr;
  for (const auto* list : {networks, peers, denied}) {
    if (list && (list->type != Node::Type::List || list->children.size() > 16 ||
        !std::ranges::all_of(list->children, [](const Node& value) {
          return value.type == Node::Type::Bytes && value.bytes.size() <= 128 && !value.bytes.contains('\0');
        }))) { return false; }
  }
  const auto includes = [](const Node* list, std::string_view name) {
    return list && std::ranges::any_of(list->children, [name](const Node& value) { return value.bytes == name; });
  };
  if ((networks && !includes(networks, "Public")) ||
      (peers && (!includes(peers, "DHT") || !includes(peers, "Plugin"))) ||
      includes(denied, "DHT") || includes(denied, "Plugin")) { return false; }
  if (networks && peers) { return true; }
  const auto saving = fileio::stateStampAt(lease.directoryHandle(), "biglybt.config.saving");
  if (!saving || *saving) { return false; }
  const auto settings = storage::ConfigFile::load(lease, "biglybt.config");
  if (!settings) { return settings.error().code == ErrorCode::Missing && (peers || defaultPluginPeers); }
  if (settings->recoverySource() != storage::RecoverySource::Primary ||
      !uniqueMainlineDictionary(settings->document().root())) { return false; }
  const auto enabled = [&](std::string_view name) {
    const auto* value = settings->document().find(name);
    return !value || (value->type == Node::Type::Integer && value->integer != 0);
  };
  const auto* plugin = settings->document().find("Peer Source Selection Default.Plugin");
  const bool pluginEnabled = plugin ? plugin->type == Node::Type::Integer && plugin->integer == 1 : defaultPluginPeers;
  return (networks || enabled("Network Selection Default.Public")) &&
      (peers || (enabled("Peer Source Selection Default.DHT") && pluginEnabled));
}

std::expected<TorrentDetails, Error> queryTorrent(const storage::ProfileLease& lease, const core::TorrentHash& hash,
    TorrentDetailQuery query) {
  try {
    auto store = take(storage::TorrentStateStore::open(lease));
    auto state = take(store.load(lease, hash));
    storage::CachedTrackerFields cachedTrackers;
    const auto authoritative = query.fileStatistics || query.restoredCompletion || query.storedTrackers ||
        query.fileMetadata || query.fileNames || query.fileWanted
        ? std::optional{take(store.readCachedView(lease, state, query.storedTrackers ? &cachedTrackers : nullptr))} : std::nullopt;
    const auto& source = authoritative ? *authoritative : state.document();
    const auto* effectiveAttributes = source.find("attributes");
    const auto originalFlags = core::originalDownloadFlags(effectiveAttributes);
    const bool isMetadataDownload = originalFlags && (*originalFlags & core::OriginalMetadataDownloadFlag) != 0;
    auto info = metadata(state, false, query.fileMetadata && isMetadataDownload);
    auto inventory = take(storage::ConfigFile::load(lease, "downloads.config"));
    const auto library = core::readLibrary(inventory.document());
    require(library.has_value(), "Invalid saved library", ErrorCode::InvalidFormat);
    const core::SavedDownload* selected = nullptr;
    for (const auto& item : library->downloads) {
      if (item.hash && *item.hash == hash) {
        require(!selected, "Ambiguous original file-details identity", ErrorCode::InvalidFormat);
        selected = &item;
      }
    }
    require(selected, "Download no longer exists in the saved library", ErrorCode::Missing);
    const auto* entries = inventory.document().find("downloads");
    const auto& entry = library->legacyMap ? inventory.document().root().children.at(selected->sourceIndex * 2 + 1)
        : entries->children.at(selected->sourceIndex);
    auto geometry = storage::readOriginalLayout(lease,state.document());
    require(geometry.has_value(), geometry ? "" : geometry.error().message, ErrorCode::InvalidFormat);
    std::optional<std::string> displayName;
    if (const auto* attributes = state.document().find("attributes")) {
      if (const auto* value = attributes->find("displayname")) {
        require(value->type == Node::Type::Bytes && value->bytes.size() <= 65536, "Invalid display name", ErrorCode::InvalidFormat);
        displayName = std::string(value->bytes);
      }
    }
    TorrentDetails result{info->name(), std::move(displayName), geometry->bytes,
        static_cast<int>(geometry->files.size()), info->num_pieces()};
    result.metadataDownload = isMetadataDownload;
    if (isMetadataDownload) {
      result.metadataSize = integer(effectiveAttributes->find("magnet.torrent.size"), 0);
      if (result.metadataSize == 0) { result.metadataSize = -1; }
      result.metadataDownloaded = integer(effectiveAttributes->find("magnet.torrent.downloaded"), 0);
      require(result.metadataDownloaded >= 0, "Invalid downloaded metadata count", ErrorCode::InvalidFormat);
    }
    if (query.fileRowsLimit && !result.metadataDownload) {
      require(geometry->files.size() <= *query.fileRowsLimit,
          "The selected files exceed the RPC row bound", ErrorCode::InvalidFormat);
    }
    result.originalMultifile = geometry->multifile;
    if (!result.metadataDownload || !query.fileMetadata || query.metadataFileProgress || query.restoredCompletion) {
      auto policy = compat::originalFilePolicy(entry, geometry->files.size());
      require(policy.has_value(), policy ? "" : policy.error().message, ErrorCode::InvalidFormat);
      std::size_t names = 0;
      result.entries.reserve(geometry->files.size());
      for (std::size_t i = 0; i < geometry->files.size(); ++i) {
        const auto& file = geometry->files[i];
        require(file.path.size() <= 32 * 1024 * 1024 - names, "File-detail paths exceed their byte limit");
        names += file.path.size();
        result.entries.push_back({static_cast<int>(i), file.path, file.bytes, (*policy)[i].priority, (*policy)[i].skipped, file.padding});
      }
    }
    if ((query.fileNames || query.absoluteFilePaths) && !result.metadataDownload) {
      const auto cachedLocation = [&](const std::filesystem::path& original) -> std::filesystem::path {
        const auto* cache = effectiveAttributes ? effectiveAttributes->find("canosavedir") : nullptr;
        if (!cache || cache->type != Node::Type::Bytes || !original.is_absolute()) { return {}; }
        const auto originalKey = pathToUtf8(original);
        if (originalKey.size() > 4096 || originalKey.find('\0') != originalKey.npos) { return {}; }
        const auto mapping = cache->bytes;
        const auto separator = mapping.find('\n');
        if (separator == mapping.npos || mapping.substr(0, separator) != originalKey) { return {}; }
        const auto target = mapping.substr(separator + 1);
        require(target.size() <= 4096 && target.find('\0') == target.npos && target.find('\n') == target.npos,
            "Saved canonical file location is unavailable", ErrorCode::InvalidFormat);
        auto cached = pathFromUtf8(target);
        require(cached.is_absolute(), "Saved canonical file location is not absolute", ErrorCode::InvalidFormat);
        return cached;
      };
      std::filesystem::path location;
      if (selected->saveFile) {
        const auto leaf = pathFromUtf8(*selected->saveFile);
        if (!leaf.empty() && leaf.filename() == leaf && leaf != "." && leaf != "..") {
          location = cachedLocation(pathFromUtf8(selected->saveDirectory) / leaf);
        }
      }
      if (location.empty()) {
        const auto root = take(storage::resolveOriginalSaveRoot(*selected, *geometry));
        require(root.saveFile.has_value(), "Saved file location is unavailable", ErrorCode::InvalidFormat);
        location = pathFromUtf8(root.saveDirectory) / pathFromUtf8(*root.saveFile);
        if (auto cached = cachedLocation(location); !cached.empty()) { location = std::move(cached); }
      }
      std::vector<std::string> originalPaths;
      originalPaths.reserve(geometry->files.size());
      std::size_t basePathBytes = 0;
      for (const auto& file : geometry->files) {
        auto path = pathToUtf8(geometry->multifile ? location / pathFromUtf8(file.path) : location);
        require(path.size() <= 1024 * 1024 - basePathBytes, "The selected file locations exceed the RPC byte bound", ErrorCode::InvalidFormat);
        basePathBytes += path.size();
        originalPaths.push_back(std::move(path));
      }
      const auto links = compat::resolveOriginalFileLinks(effectiveAttributes ? effectiveAttributes->find("filelinks2") : nullptr, originalPaths);
      require(links.has_value(), "Saved file links are unavailable", ErrorCode::InvalidFormat);
      if (query.fileNames) { result.rpcFileNames.emplace().reserve(originalPaths.size()); }
      if (query.absoluteFilePaths) { result.absoluteFilePaths.emplace().reserve(originalPaths.size()); }
      std::size_t remaining = 1024 * 1024;
      std::size_t remainingAbsolute = 1024 * 1024;
      const auto displayPath = [](const std::filesystem::path& path) {
        std::error_code error;
        // Java resolves an existing file's parent while preserving its leaf spelling.
        const bool preserveLeaf = std::filesystem::exists(path, error) && !path.parent_path().empty();
        if (error) { return path; }
        const auto resolved = std::filesystem::weakly_canonical(preserveLeaf ? path.parent_path() : path, error);
        if (error) { return path; }
        return preserveLeaf ? resolved / path.filename() : resolved;
      };
      const auto canonicalRoot = query.fileNames && geometry->multifile ? displayPath(location) : std::filesystem::path{};
      for (std::size_t index = 0; index < originalPaths.size(); ++index) {
        const auto target = pathFromUtf8(links->byIndex[index] ? links->byIndex[index]->target : originalPaths[index]);
        require(target.is_absolute() && !target.filename().empty(), "Saved file target is unavailable", ErrorCode::InvalidFormat);
        if (result.rpcFileNames) {
          const auto relative = geometry->multifile ? displayPath(target).lexically_relative(canonicalRoot) : std::filesystem::path{};
          const bool relativeToDownload = !relative.empty() && *relative.begin() != "..";
          const auto path = geometry->multifile ? (relativeToDownload ? relative : target) : target.filename();
          auto name = relativeToDownload && relative == "." ? std::string{} : pathToUtf8(path);
          require(name.size() <= remaining, "The selected file names exceed the RPC reply bound", ErrorCode::InvalidFormat);
          remaining -= name.size();
          result.rpcFileNames->push_back(std::move(name));
        }
        if (result.absoluteFilePaths) {
          auto absolute = pathToUtf8(target);
          require(absolute.size() <= remainingAbsolute, "The selected file paths exceed the RPC reply bound", ErrorCode::InvalidFormat);
          remainingAbsolute -= absolute.size();
          result.absoluteFilePaths->push_back(std::move(absolute));
        }
      }
    }
    if (query.rateLimits) {
      const auto rate = [&](std::string_view name) {
        const auto* value = entry.find(name);
        if (!value) { return std::int32_t{}; }
        require(value->type == Node::Type::Integer, "Invalid original torrent rate limit", ErrorCode::InvalidFormat);
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(value->integer));
      };
      result.rateLimits = TorrentRateLimits{rate("maxdl"), rate("maxul")};
    }
    if (((query.fileStatistics || query.fileWanted) && !result.metadataDownload) || query.restoredCompletion) {
      const Node emptyAttributes(Node::Type::Dictionary);
      const auto* attributes = source.find("attributes");
      if (!attributes) { attributes = &emptyAttributes; }
      const auto kinds = take(storage::readRequestedOriginalStorageTypes(lease, *geometry, *attributes));
      const auto restored = take(storage::readOriginalFilePolicies(entry, kinds.requested));
      if (query.restoredCompletion) {
        result.restoredCompletion = storage::restoredOriginalCompletion(*geometry,restored.restored,*attributes,
            selected->completedBytes);
      }
      if (query.fileWanted && !result.metadataDownload) {
        auto& wanted = result.rpcFileWanted.emplace();
        wanted.reserve(geometry->files.size());
        for (std::size_t index = 0; index < geometry->files.size(); ++index) {
          const auto kind = kinds.requested[index];
          const bool deleted = kind == storage::OriginalStorageKind::Compact ||
              kind == storage::OriginalStorageKind::ReorderedCompact;
          wanted.push_back(!restored.restored[index].skipped && !deleted);
        }
      }
      if (query.fileStatistics && !result.metadataDownload) {
        const auto* downloaded = attributes->find("filedownloaded");
        const auto* counts = downloaded ? downloaded->find("downloaded") : nullptr;
        const bool hasList = counts && counts->type == Node::Type::List;
        auto& statistics = result.fileStatistics.emplace();
        statistics.reserve(geometry->files.size());
        bool readCounts = hasList;
        for (std::size_t index = 0; index < geometry->files.size(); ++index) {
          std::int64_t bytes = 0;
          if (readCounts && index < counts->children.size()) {
            const auto& value = counts->children[index];
            if (value.type == Node::Type::Integer) { bytes = value.integer; }
            else { readCounts = false; }
          }
          const auto kind = kinds.requested[index];
          const bool deleted = kind == storage::OriginalStorageKind::Compact ||
              kind == storage::OriginalStorageKind::ReorderedCompact;
          statistics.push_back({bytes, !restored.restored[index].skipped && !deleted,
              restored.restored[index].priority});
        }
      }
    }
    result.pieceLength=info->piece_length();result.privateTorrent=info->priv();result.comment=info->comment().substr(0,65536);result.creator=info->creator().substr(0,4096);result.created=info->creation_date();
    for(const auto& tracker:info->trackers()){if(result.trackers.size()>=256){break;}result.trackers.emplace_back(tracker.url,tracker.tier);}
    if (query.storedTrackers && !cachedTrackers.unavailable) {
      result.storedTrackers = storage::projectTorrentTrackers(source, true, cachedTrackers.groupList, cachedTrackers.primary);
      result.storedTrackerSetsComplete = cachedTrackers.groupList;
      auto& seeds = result.rpcWebSeeds.emplace();
      for (const auto& entry : info->web_seeds()) { seeds.urls.push_back(entry.url); }
      const auto* sources = effectiveAttributes ? effectiveAttributes->find("peersources") : nullptr;
      if (sources && sources->type == Node::Type::List) {
        result.rpcIncoming.enabled = std::ranges::any_of(sources->children, [](const auto& value) {
          return value.type == Node::Type::Bytes && value.bytes == "Incoming";
        });
      } else if (!sources) {
        const auto settings = storage::ConfigFile::load(lease, "biglybt.config");
        const auto* enabled = settings ? settings->document().find("Peer Source Selection Default.Incoming") : nullptr;
        result.rpcIncoming.enabled = (settings || settings.error().code == ErrorCode::Missing) &&
            (!enabled || (enabled->type == Node::Type::Integer && enabled->integer != 0));
      }
      const auto* denied = effectiveAttributes ? effectiveAttributes->find("peersourcesdenied") : nullptr;
      if (denied && denied->type == Node::Type::List && std::ranges::any_of(denied->children, [](const auto& value) {
        return value.type == Node::Type::Bytes && value.bytes == "Incoming";
      })) {
        result.rpcIncoming.enabled = false;
      }
      if (query.mainlineHistory && !result.privateTorrent && originalFlags && !result.metadataDownload && selected->persistent &&
          !state.recoveredBackup() && inventory.recoverySource() == storage::RecoverySource::Primary) {
        const auto generation = readMainlineLibraryGeneration(entry, effectiveAttributes);
        if (generation && permitsMainlineHistory(lease, source, effectiveAttributes, query.defaultPluginPeers)) {
          const auto identity = storage::originalTorrentIdentityFromLibtorrent(source, *info);
          if (identity && storage::validateOriginalTorrentKey(*identity, hash, true)) {
            result.mainlineHistorySource = TorrentDetails::MainlineHistorySource{identity->full, *generation};
          }
        }
      }
    }
    return result;
  }
  catch (const Failure& failure) { return std::unexpected(failure.error); }
  catch (const std::exception& failure) { return std::unexpected(Error{ErrorCode::Io, failure.what()}); }
}
} // namespace biglybtc::engine
