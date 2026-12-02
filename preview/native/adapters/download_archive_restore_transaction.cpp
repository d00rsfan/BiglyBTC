// SPDX-License-Identifier: GPL-2.0-or-later
#include "download_archive_restore.hpp"
#include "download_archive_payload.hpp"
#include "download_archive_tags.hpp"
#include "category_store.hpp"
#include "encoded_document.hpp"
#include "file_operation_digest.hpp"
#include "file_operation_io.hpp"
#include "file_policy_commands.hpp"
#include "original_filename_policy.hpp"
#include "original_identity_digest.hpp"
#include "original_selection_group.hpp"
#include "original_storage_defaults.hpp"
#include "profile_transaction_pending.hpp"
#include "state_directory_listing.hpp"
#include "torrent_state.hpp"
#include "../platform/utf8_path.hpp"
#include "biglybtc/saved_download_tags.hpp"
#include "biglybtc/library.hpp"
#include "biglybtc/saved_services.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <set>
#include <new>

namespace biglybtc::storage {
namespace {
using namespace detail;
using Node = core::Node;
namespace fs = std::filesystem;
using namespace archiveJournal;
constexpr char StateTemp[] = "BiglyBTC.archive-restore.state";
constexpr char FileTemp[] = "BiglyBTC.archive-restore.file";
constexpr char CacheTemp[] = "BiglyBTC.archive-restore.cache";
constexpr char CacheBackupTemp[] = "BiglyBTC.archive-restore.cache-backup";
constexpr char Inventory[] = "downloads.config";
constexpr char TagsConfiguration[] = "tag.config";
constexpr char TrackerConfiguration[] = "tracker.config";
constexpr char CategoriesConfiguration[] = "categories.config";
constexpr std::size_t MaximumAssets = 1024;
constexpr std::size_t MaximumDepth = 24;
constexpr std::string_view TagMoveJournalPrefix = "d6:schema27:BiglyBTC.ArchiveTagMoves.V1";
constexpr std::string_view MetainfoTagMoveJournalPrefix = "d6:schema27:BiglyBTC.ArchiveTagMoves.V2";
constexpr std::string_view FileActionJournalPrefix = "d6:schema27:BiglyBTC.ArchiveTagMoves.V3";
constexpr std::string_view FilePathJournalPrefix = "d6:schema27:BiglyBTC.ArchiveTagMoves.V4";
constexpr std::string_view MetainfoRenameJournalPrefix = "d6:schema27:BiglyBTC.ArchiveTagMoves.V5";

void require(bool condition, ErrorCode code, const char* message) {
  if (!condition) { throw Error{code, message}; }
}

template<class T>
T take(std::expected<T, Error> result) {
  if (!result) { throw std::move(result.error()); }
  return std::move(*result);
}

void take(std::expected<void, Error> result) {
  if (!result) { throw std::move(result.error()); }
}

std::string bytes(std::string_view value) {
  return std::to_string(value.size()) + ':' + std::string(value);
}

std::string stampId(const StateStamp& stamp) {
  return std::to_string(stamp.device) + ':' + std::to_string(stamp.inode);
}

std::string_view value(const Node& row, const char* key) {
  const auto* field = row.find(key);
  require(field && field->type == Node::Type::Bytes, ErrorCode::InvalidFormat, "Incomplete archive restore journal");
  return field->bytes;
}

struct Image {
  std::string beforeDigest;
  std::string after;
};

struct Asset {
  fs::path path;
  std::string sourceId;
  std::optional<std::string> data;
};

struct MetainfoRemoval {
  fs::path leaf;
  std::string directoryId;
  std::optional<Asset> primary;
  std::optional<Asset> backup;
  std::optional<fs::path> configuredDirectory{};
};

struct PayloadAsset {
  fs::path path;
  std::string stamp;
};
struct PayloadRemoval {
  fs::path root;
  bool recycle;
  std::vector<PayloadAsset> files;
  std::vector<PayloadAsset> directories{};
  std::vector<PayloadAsset> ignored{};
};

enum class Operation { Restore, Export, Discard };

struct Plan {
  core::TorrentHash hash;
  std::string profileId;
  std::string activeId;
  std::string archiveId;
  Image inventory;
  Image catalog;
  Asset state;
  std::vector<Asset> auxiliary;
  Operation operation = Operation::Restore;
  std::string sourceStateDigest;
  std::optional<Asset> sourceBackup;
  std::map<std::string, Image> cache;
  std::optional<Image> tags;
  std::optional<MetainfoRemoval> metainfo{};
  std::optional<PayloadRemoval> payload{};
  std::vector<ArchivePostRestoreAction> tagMoves{};
  std::optional<Image> tracker{};
  std::optional<Image> categories{};
};

struct TagMoveJournal {
  core::TorrentHash hash;
  std::string profileId;
  std::vector<ArchivePostRestoreAction> steps;
  std::size_t next = 0;
};

bool hasMetainfoMoves(const std::vector<ArchivePostRestoreAction>& moves) {
  return std::ranges::any_of(moves, [](const auto& step) {
    const auto* move = std::get_if<ArchiveTagMove>(&step);
    return move && move->metainfo;
  });
}

bool hasFileActions(const std::vector<ArchivePostRestoreAction>& moves) {
  return std::ranges::any_of(moves, [](const auto& step) { return std::holds_alternative<ArchiveFileAction>(step); });
}

bool hasFilePathActions(const std::vector<ArchivePostRestoreAction>& moves) {
  return std::ranges::any_of(moves, [](const auto& step) { return std::holds_alternative<ArchiveFilePathAction>(step); });
}

bool hasMetainfoRenames(const std::vector<ArchivePostRestoreAction>& moves) {
  return std::ranges::any_of(moves, [](const auto& step) { return std::holds_alternative<ArchiveMetainfoRename>(step); });
}

bool hasDataRenames(const std::vector<ArchivePostRestoreAction>& moves) {
  return std::ranges::any_of(moves, [](const auto& step) { return std::holds_alternative<ArchiveDataRename>(step); });
}

std::string encodeTagMoves(const std::vector<ArchivePostRestoreAction>& moves) {
  std::string out = "l";
  for (const auto& step : moves) {
    if (const auto* move = std::get_if<ArchiveTagMove>(&step)) {
      out += move->metainfo ? "d9:directory" + bytes(move->directory) + 'e' : bytes(move->directory);
      continue;
    }
    if (const auto* file = std::get_if<ArchiveFilePathAction>(&step)) {
      out += "d11:destination" + bytes(file->destination) + "5:indexi" + std::to_string(file->index) + "ee";
      continue;
    }
    if (const auto* rename=std::get_if<ArchiveMetainfoRename>(&step)) {
      out+="d12:metainfoName"+bytes(rename->stem)+'e';
      continue;
    }
    if (const auto* rename=std::get_if<ArchiveDataRename>(&step)) {
      out+="d8:dataName"+bytes(rename->name)+'e';
      continue;
    }
    const auto& file = std::get<ArchiveFileAction>(step);
    out += "d5:indexi" + std::to_string(file.index) + "e8:priorityi" + std::to_string(file.priority) + 'e';
    if (file.selection) { out += *file.selection ? "7:skippedi1e" : "7:skippedi0e"; }
    out += 'e';
  }
  return out + 'e';
}

std::vector<ArchivePostRestoreAction> decodeTagMoves(const Node& root) {
  const auto* moves = root.find("tagMoves");
  require(moves && moves->type == Node::Type::List && !moves->children.empty() &&
      moves->children.size() <= MaximumArchivePostRestoreActions, ErrorCode::InvalidFormat, "Invalid archive tag action list");
  std::vector<ArchivePostRestoreAction> steps;
  steps.reserve(moves->children.size());
  for (const auto& move : moves->children) {
    if (const auto* name=move.find("dataName")) {
      require(move.children.size()==2&&name->type==Node::Type::Bytes&&!name->bytes.empty()&&name->bytes.size()<=255,
          ErrorCode::InvalidFormat,"Invalid archive save name");
      steps.emplace_back(ArchiveDataRename{std::string(name->bytes)});
      continue;
    }
    if (const auto* name=move.find("metainfoName")) {
      require(move.children.size()==2&&name->type==Node::Type::Bytes&&!name->bytes.empty()&&name->bytes.size()<=255,
          ErrorCode::InvalidFormat,"Invalid archive metainfo name");
      steps.emplace_back(ArchiveMetainfoRename{std::string(name->bytes)});
      continue;
    }
    if (const auto* index = move.find("index")) {
      require(index->type == Node::Type::Integer && index->integer >= 0 && index->integer < 100000,
          ErrorCode::InvalidFormat, "Invalid archive file action index");
      if (const auto* target = move.find("destination")) {
        require(target->type == Node::Type::Bytes && target->bytes.size() <= 32768,
            ErrorCode::InvalidFormat, "Invalid archive file action destination");
        steps.emplace_back(ArchiveFilePathAction{static_cast<std::size_t>(index->integer), std::string(target->bytes)});
        continue;
      }
      const auto* priority = move.find("priority");
      const auto* skipped = move.find("skipped");
      require(priority && priority->type == Node::Type::Integer && priority->integer > std::numeric_limits<std::int32_t>::min() &&
          priority->integer <= std::numeric_limits<std::int32_t>::max(), ErrorCode::InvalidFormat, "Invalid archive file action");
      require(!skipped || (skipped->type == Node::Type::Integer &&
          (skipped->integer == 0 || (skipped->integer == 1 && priority->integer == 0))),
          ErrorCode::InvalidFormat, "Invalid archive file selection");
      steps.emplace_back(ArchiveFileAction{static_cast<std::size_t>(index->integer), static_cast<std::int32_t>(priority->integer),
          skipped ? std::optional<bool>{skipped->integer == 1} : std::nullopt});
      continue;
    }
    const bool metainfo = move.type == Node::Type::Dictionary;
    require(move.type == Node::Type::Bytes || (metainfo && move.children.size() == 2),
        ErrorCode::InvalidFormat, "Invalid archive tag move entry");
    const auto directory = metainfo ? value(move, "directory") : move.bytes;
    require(!directory.empty() && directory.size() <= 32768, ErrorCode::InvalidFormat, "Invalid archive tag move directory");
    steps.emplace_back(ArchiveTagMove{std::string(directory), metainfo});
  }
  return steps;
}

std::string encodeTagMoveJournal(const TagMoveJournal& plan) {
  const auto hash = plan.hash.bytes();
  const auto prefix = hasMetainfoRenames(plan.steps) ? MetainfoRenameJournalPrefix :
      hasFilePathActions(plan.steps) ? FilePathJournalPrefix : hasFileActions(plan.steps) ? FileActionJournalPrefix :
      hasMetainfoMoves(plan.steps) ? MetainfoTagMoveJournalPrefix : TagMoveJournalPrefix;
  return std::string(prefix) + "4:hash" + bytes({reinterpret_cast<const char*>(hash.data()), hash.size()})
      + "4:nexti" + std::to_string(plan.next) + "e7:profile" + bytes(plan.profileId)
      + "8:tagMoves" + encodeTagMoves(plan.steps) + 'e';
}

TagMoveJournal decodeTagMoveJournal(const std::string& encoded) {
  const auto document = core::Document::parse(encoded, compatibleConfigLimits());
  require(document.has_value(), ErrorCode::InvalidFormat, "Invalid archive tag move journal");
  const auto& root = document->root();
  const auto hash = core::TorrentHash::parse(value(root, "hash"));
  auto steps = decodeTagMoves(root);
  const auto* next = root.find("next");
  require(hash && hash->bytes().size() == 20 && next && next->type == Node::Type::Integer && next->integer >= 0 &&
      static_cast<std::uint64_t>(next->integer) <= steps.size(), ErrorCode::InvalidFormat, "Invalid archive tag move progress");
  TagMoveJournal plan{*hash, std::string(value(root, "profile")), std::move(steps), static_cast<std::size_t>(next->integer)};
  require(encodeTagMoveJournal(plan) == encoded, ErrorCode::InvalidFormat, "Noncanonical archive tag move journal");
  return plan;
}

std::string payloadStamp(const StateStamp& stamp) {
  return fileop::digest(stampId(stamp)+':'+std::to_string(stamp.size)+':'+std::to_string(stamp.links)
      +':'+std::to_string(stamp.owner)+':'+std::to_string(stamp.group)+':'+std::to_string(stamp.mode)
      +':'+std::to_string(stamp.modified.tv_sec)+':'+std::to_string(stamp.modified.tv_nsec)
      +':'+std::to_string(stamp.changed.tv_sec)+':'+std::to_string(stamp.changed.tv_nsec));
}

// Directory sizes, timestamps and link counts change as their own
// planned children disappear, so replay checks the stable identity.
std::string payloadDirectoryStamp(const StateStamp& stamp) {
  return fileop::digest(stampId(stamp)+':'+std::to_string(stamp.owner)+':'+std::to_string(stamp.group)
      +':'+std::to_string(stamp.mode));
}

bool within(const fs::path& parent,const fs::path& path) {
  auto current=path.begin();
  for(const auto& part:parent){
    if(current==path.end()||!sameFilesystemComponent(part,*current)){return false;}
    ++current;
  }
  return true;
}

std::string encode(const Plan& plan) {
  const auto image = [](const Image& entry) {
    return "d5:after" + bytes(entry.after) + "6:before" + bytes(entry.beforeDigest) + 'e';
  };
  const auto asset = [](const Asset& entry) {
    return "d2:id" + bytes(entry.sourceId) + "4:path" + bytes(platform::pathToUtf8(entry.path))
        + (entry.data ? "5:value" + bytes(*entry.data) : std::string{}) + 'e';
  };
  const auto hash = plan.hash.bytes();
  auto out = std::string("d");
  if (plan.operation != Operation::Discard) { out += "6:active" + bytes(plan.activeId); }
  out += "7:archive" + bytes(plan.archiveId) + "9:auxiliaryl";
  for (const auto& entry : plan.auxiliary) { out += asset(entry); }
  out += 'e';
  if (plan.sourceBackup) { out += "6:backup" + asset(*plan.sourceBackup); }
  if (plan.operation == Operation::Export) {
    out += "5:cached";
    for (const auto& [leaf, files] : plan.cache) { out += bytes(leaf) + image(files); }
    out += 'e';
  }
  out += "7:catalog" + image(plan.catalog);
  if (plan.categories) { out += "10:categories" + image(*plan.categories); }
  out += "4:hash" + bytes({reinterpret_cast<const char*>(hash.data()), hash.size()});
  if (plan.operation != Operation::Discard) { out += "9:inventory" + image(plan.inventory); }
  out += "7:profile" + bytes(plan.profileId) + "5:state" + asset(plan.state);
  if (!plan.sourceStateDigest.empty()) { out += "11:stateDigest" + bytes(plan.sourceStateDigest); }
  if (plan.tags) { out += "4:tags" + image(*plan.tags); }
  if (!plan.tagMoves.empty()) { out += "8:tagMoves" + encodeTagMoves(plan.tagMoves); }
  if (plan.tracker) { out += "7:tracker" + image(*plan.tracker); }
  if (plan.metainfo) {
    const auto& removal=*plan.metainfo;
    out += "8:metainfod";
    if (removal.backup) { out += "6:backup" + asset(*removal.backup); }
    if (removal.configuredDirectory) {
      out += "9:directory" + bytes(platform::pathToUtf8(*removal.configuredDirectory));
    }
    out += "2:id" + bytes(removal.directoryId) + "4:leaf" + bytes(platform::pathToUtf8(removal.leaf));
    if (removal.primary) { out += "7:primary" + asset(*removal.primary); }
    out += 'e';
  }
  if (plan.payload) {
    const auto& removal=*plan.payload;
    const auto writeEntries=[&](std::string_view key,const std::vector<PayloadAsset>& entries) {
      out += bytes(key)+'l';
      for (const auto& entry:entries) {
        out += "d4:path"+bytes(platform::pathToUtf8(entry.path))+"5:stamp"+bytes(entry.stamp)+'e';
      }
      out += 'e';
    };
    out += "7:payloadd";
    if (!removal.directories.empty()||!removal.ignored.empty()) { writeEntries("directories",removal.directories); }
    writeEntries("files",removal.files);
    if (!removal.ignored.empty()) { writeEntries("ignored",removal.ignored); }
    out += "7:recyclei"+std::to_string(removal.recycle)+"e4:root"+bytes(platform::pathToUtf8(removal.root))+'e';
    if (!removal.ignored.empty()) { return out+"7:versioni9ee"; }
    return out+(removal.directories.empty()?"7:versioni7ee":"7:versioni8ee");
  }
  if (plan.metainfo) { return out+(plan.metainfo->configuredDirectory?"7:versioni6ee":"7:versioni5ee"); }
  if (plan.operation == Operation::Discard) { return out + "7:versioni4ee"; }
  if (hasDataRenames(plan.tagMoves)) { return out + "7:versioni18ee"; }
  if (hasMetainfoRenames(plan.tagMoves)) { return out + "7:versioni17ee"; }
  if (hasFilePathActions(plan.tagMoves)) { return out + "7:versioni16ee"; }
  if (hasFileActions(plan.tagMoves)) { return out + "7:versioni15ee"; }
  if (plan.categories) { return out + "7:versioni14ee"; }
  if (plan.tracker) { return out + "7:versioni13ee"; }
  if (!plan.tagMoves.empty()) { return out + (hasMetainfoMoves(plan.tagMoves) ? "7:versioni12ee" : "7:versioni11ee"); }
  if (plan.operation == Operation::Restore && !plan.sourceStateDigest.empty()) { return out + "7:versioni10ee"; }
  out += plan.tags ? "7:versioni3ee" : plan.operation == Operation::Export ? "7:versioni2ee" : "7:versioni1ee";
  return out;
}

Asset readAsset(const Node& entry) {
  auto path = platform::pathFromUtf8(value(entry, "path"));
  require(path == path.lexically_normal() && !path.has_root_path(), ErrorCode::UnsafePath,
      "Invalid relative archive state path");
  std::size_t depth = 0;
  for (const auto& leaf : path) {
    require(!leaf.empty() && leaf != "." && leaf != ".." && leaf != FileTemp
        && platform::pathToUtf8(leaf).find('\0') == std::string::npos && ++depth <= MaximumDepth,
        ErrorCode::UnsafePath, "Unsafe archive state filename in restore journal");
  }
  Asset asset{std::move(path), std::string(value(entry, "id")), {}};
  if (entry.find("value")) { asset.data = value(entry, "value"); }
  require(!asset.sourceId.empty(), ErrorCode::InvalidFormat, "Archive state has no source identity");
  return asset;
}

fs::path metainfoBackup(const fs::path& leaf) {
  return platform::pathFromUtf8(platform::pathToUtf8(leaf) + ".bak");
}

void validateMetainfoLeaf(const fs::path& leaf) {
  require(leaf==leaf.filename()&&leaf.extension()==".torrent"&&leaf.native().size()<=251
      &&leaf.native().find('\0')==fs::path::string_type::npos&&leaf.native().find('\n')==fs::path::string_type::npos,
      ErrorCode::UnsafePath,
      "Archived metainfo must name an original .torrent file");
}

void validateMetainfo(const Asset& asset, const fs::path& leaf, const core::TorrentHash& hash) {
  require(asset.path==leaf&&asset.data.has_value(),ErrorCode::InvalidFormat,"Invalid archived metainfo intent");
  const auto metadata=EncodedDocument::parse(*asset.data,compatibleConfigLimits());
  require(metadata.has_value(),ErrorCode::InvalidFormat,"Archived metainfo is unreadable");
  take(validateOriginalTorrentKey(take(digestOriginalTorrentIdentity(metadata->document())),hash));
}

Plan decode(const std::string& encoded) {
  const auto document = core::Document::parse(encoded, compatibleConfigLimits());
  require(document.has_value(), ErrorCode::InvalidFormat, "Archive restore journal is incomplete or unreadable");
  const auto& root = document->root();
  const auto* version = root.find("version");
  require(version && version->type == Node::Type::Integer && version->integer >= 1 && version->integer <= 18, ErrorCode::Unsupported,
      "Unknown archive restore journal version");
  const auto hash = core::TorrentHash::parse(value(root, "hash"));
  require(hash && hash->bytes().size() == 20, ErrorCode::InvalidFormat, "Invalid restore journal torrent identity");
  const auto image = [](const Node& map, const char* key) {
    const auto* entry = map.find(key);
    require(entry != nullptr, ErrorCode::InvalidFormat, "Missing archive restore configuration image");
    return Image{std::string(value(*entry, "before")), std::string(value(*entry, "after"))};
  };
  const auto* tree = root.find("auxiliary");
  const auto* state = root.find("state");
  require(tree && tree->type == Node::Type::List && tree->children.size() <= MaximumAssets && state,
      ErrorCode::InvalidFormat, "Invalid archive restore state manifest");
  const bool restoreWithFileActions = version->integer >= 15;
  const bool restoreWithCategories = version->integer == 14 || (restoreWithFileActions && root.find("categories"));
  const bool restoreWithTracker = version->integer == 13 || ((restoreWithCategories || restoreWithFileActions) && root.find("tracker"));
  const bool restoreWithMoves = version->integer == 11 || version->integer == 12 || restoreWithFileActions ||
      ((restoreWithTracker || restoreWithCategories) && root.find("tagMoves"));
  const bool restoreWithStateEdit = version->integer == 10 ||
      ((restoreWithMoves || restoreWithTracker || restoreWithCategories) && root.find("stateDigest"));
  const auto operation = version->integer >= 4 && version->integer <= 9 ? Operation::Discard
      : version->integer == 2 ? Operation::Export : Operation::Restore;
  const bool discard = operation == Operation::Discard;
  Plan plan{*hash, std::string(value(root, "profile")), discard ? std::string{} : std::string(value(root, "active")),
      std::string(value(root, "archive")), discard ? Image{} : image(root, "inventory"), image(root, "catalog"),
      readAsset(*state), {}, operation, {}, {}, {}, {}};
  require(plan.state.data && plan.state.path == hash->hex() + ".dat", ErrorCode::InvalidFormat,
      "Archive restore journal state has the wrong filename");
  if (operation != Operation::Restore) {
    if (const auto* backup = root.find("backup")) {
      plan.sourceBackup = readAsset(*backup);
      require(plan.sourceBackup->data && plan.sourceBackup->path == hash->hex() + ".dat.bak", ErrorCode::InvalidFormat,
          "Archive journal has an invalid source backup");
    }
  }
  if (operation == Operation::Export || restoreWithStateEdit) {
    plan.sourceStateDigest = value(root, "stateDigest");
    require(plan.sourceStateDigest.size() == 64 && plan.sourceStateDigest.find_first_not_of("0123456789abcdef") == std::string::npos,
        ErrorCode::InvalidFormat, "Archive journal has no source state digest");
  }
  if (operation == Operation::Export) {
    const auto* cache = root.find("cache");
    require(cache && cache->type == Node::Type::Dictionary, ErrorCode::InvalidFormat, "Invalid archive journal cache edits");
    for (const auto* leaf : {"cache.dat", "cache.dat.bak"}) {
      if (cache->find(leaf)) { plan.cache.emplace(leaf, image(*cache, leaf)); }
    }
  }
  if (version->integer == 3 || restoreWithStateEdit || restoreWithMoves || restoreWithTracker || restoreWithCategories) {
    plan.tags = image(root, "tags");
    const auto savedTags = core::readSavedDownloadTags(plan.tags->after);
    require(savedTags && savedTags->issues.empty(), ErrorCode::InvalidFormat, "Invalid archived tag postimage");
  }
  if (restoreWithCategories) {
    plan.categories = image(root, "categories");
    require(core::readSavedCategories(plan.categories->after).has_value(), ErrorCode::InvalidFormat,
        "Invalid archived category definitions");
  }
  if (restoreWithMoves) { plan.tagMoves = decodeTagMoves(root); }
  if (restoreWithTracker) {
    plan.tracker = image(root, "tracker");
    const auto trackerDocument = core::Document::parse(plan.tracker->after);
    const auto saved = trackerDocument ? core::readSavedHosting(*trackerDocument) : std::unexpected(core::SavedServiceError::Root);
    const auto key = value(root, "hash");
    require(saved && !saved->records.empty(), ErrorCode::InvalidFormat, "Invalid archived tracker postimage");
    const auto& row = saved->records.back();
    require(row.hash == key && !row.duplicateIdentity && row.persistent == true && row.passive == false
        && (row.status == 2 || row.status == 3) && row.dateAdded.value_or(0) > 0 && !row.torrentFile,
        ErrorCode::InvalidFormat, "Archived tracker postimage has the wrong selected record");
  }
  if (version->integer==5||version->integer==6||root.find("metainfo")) {
    const auto* metainfo=root.find("metainfo");
    require(version->integer>=5&&metainfo&&metainfo->type==Node::Type::Dictionary,ErrorCode::InvalidFormat,
        "Missing archived metainfo intent");
    MetainfoRemoval removal{platform::pathFromUtf8(value(*metainfo,"leaf")),std::string(value(*metainfo,"id")),{}, {}};
    validateMetainfoLeaf(removal.leaf);
    if (version->integer==6||(version->integer>=7&&metainfo->find("directory"))) {
      removal.configuredDirectory=platform::pathFromUtf8(value(*metainfo,"directory"));
      fileop::pathShape(*removal.configuredDirectory);
    }
    require(!removal.directoryId.empty(),ErrorCode::InvalidFormat,"Archived metainfo has no directory identity");
    if (const auto* primary=metainfo->find("primary")) {
      removal.primary=readAsset(*primary);
      validateMetainfo(*removal.primary,removal.leaf,*hash);
    }
    if (const auto* backup=metainfo->find("backup")) {
      removal.backup=readAsset(*backup);
      validateMetainfo(*removal.backup,metainfoBackup(removal.leaf),*hash);
    }
    plan.metainfo=std::move(removal);
  }
  if (operation == Operation::Discard && version->integer >= 7) {
    const auto* payload=root.find("payload");
    require(payload&&payload->type==Node::Type::Dictionary,ErrorCode::InvalidFormat,"Missing archived payload intent");
    const auto* recycle=payload->find("recycle");
    require(recycle&&recycle->type==Node::Type::Integer&&(recycle->integer==0||recycle->integer==1),
        ErrorCode::InvalidFormat,"Invalid archived payload journal geometry");
    PayloadRemoval removal{platform::pathFromUtf8(value(*payload,"root")),recycle->integer==1,{}};
    fileop::pathShape(removal.root);
    std::set<fs::path,FilesystemPathLess> paths;
    const auto readEntries=[&](const char* key,std::size_t maximum,bool allowEmpty) {
      const auto* entries=payload->find(key);
      require(entries&&entries->type==Node::Type::List&&entries->children.size()<=maximum
          &&(allowEmpty||!entries->children.empty()),ErrorCode::InvalidFormat,"Invalid archived payload journal entries");
      std::vector<PayloadAsset> result;
      for (const auto& entry:entries->children) {
        auto path=platform::pathFromUtf8(value(entry,"path"));
        fileop::pathShape(path);
        const auto stamp=value(entry,"stamp");
        require(within(removal.root,path)&&paths.insert(path).second&&stamp.size()==64,
            ErrorCode::UnsafePath,"Invalid archived payload journal path");
        result.push_back({std::move(path),std::string(stamp)});
      }
      return result;
    };
    removal.files=readEntries("files",100000,version->integer>=8);
    if (version->integer>=8) {
      removal.directories=readEntries("directories",MaximumArchivePayloadDirectories,version->integer==9);
    }
    if (version->integer==9) {
      removal.ignored=readEntries("ignored",MaximumArchivePayloadDirectories,false);
    }
    plan.payload=std::move(removal);
  }
  std::map<fs::path, bool, FilesystemPathLess> paths;
  for (const auto& entry : tree->children) {
    auto asset = readAsset(entry);
    if (plan.auxiliary.empty()) {
      require(asset.path.empty() && !asset.data, ErrorCode::InvalidFormat, "Missing archive auxiliary root");
    } else {
      const auto parent = paths.find(asset.path.parent_path());
      require(!asset.path.empty() && parent != paths.end() && parent->second, ErrorCode::InvalidFormat,
          "Missing parent for archived auxiliary path");
    }
    require(paths.emplace(asset.path, !asset.data).second, ErrorCode::InvalidFormat, "Duplicate archived auxiliary path");
    plan.auxiliary.push_back(std::move(asset));
  }
  const auto stateDocument = EncodedDocument::parse(*plan.state.data, compatibleConfigLimits());
  require(stateDocument.has_value(), ErrorCode::InvalidFormat, "Invalid archived state in restore journal");
  take(validateOriginalTorrentKey(take(digestOriginalTorrentIdentity(stateDocument->document())), *hash));
  if (!discard) {
    const auto inventory = core::Document::parse(plan.inventory.after, compatibleConfigLimits());
    require(inventory.has_value(), ErrorCode::InvalidFormat, "Invalid library inventory in archive restore journal");
    const auto library = core::readLibrary(*inventory);
    require(library && std::ranges::count_if(library->downloads, [&](const auto& row) { return row.hash == hash; }) == (operation == Operation::Restore ? 1 : 0),
        ErrorCode::InvalidFormat, "Archive journal library image has the wrong selected torrent count");
  }
  const auto catalog = core::Document::parse(plan.catalog.after, compatibleConfigLimits());
  const auto* stubs = catalog ? catalog->find("stubs") : nullptr;
  require(stubs && stubs->type == Node::Type::List && std::ranges::count_if(stubs->children, [&](const Node& row) {
    const auto* key = row.find("hash");
    return key && key->type == Node::Type::Bytes && core::TorrentHash::parse(key->bytes) == hash;
  }) == (operation == Operation::Export ? 1 : 0), ErrorCode::InvalidFormat, "Archive journal catalog image has the wrong selected torrent count");
  require(encode(plan) == encoded, ErrorCode::InvalidFormat, "Noncanonical archive restore journal");
  return plan;
}

ProfileFileSnapshot capture(StateHandle directory, const fs::path& leaf) {
  return take(captureProfileFile(directory, platform::pathToUtf8(leaf), compatibleConfigLimits().inputBytes));
}

std::string digest(const std::optional<std::string>& data) {
  return data ? fileop::digest(*data) : std::string{};
}

void verifyImage(const ProfileFileSnapshot& current, const Image& image) {
  require(current.bytes == image.after || digest(current.bytes) == image.beforeDigest, ErrorCode::Conflict,
      "Original archive or library changed during restoration");
}

std::optional<Image> prepareTrackerImage(const ProfileLease& lease, const core::TorrentHash& hash,
    ArchiveTrackerAction action, bool hostRequestedOnPublic, std::optional<ArchiveTrackerChange>& result) {
  const auto root = lease.directoryHandle();
  require(!take(stateStampAt(root, "tracker.config.saving")), ErrorCode::Conflict, "Resolve the saved tracker recovery first");
  const auto current = capture(root, TrackerConfiguration);
  require(current.bytes || !take(stateStampAt(root, "tracker.config.bak")), ErrorCode::Conflict,
      "Resolve the saved tracker backup first");
  auto document = core::Document::parse(current.bytes.value_or("de"));
  require(document.has_value(), ErrorCode::InvalidFormat, "Cannot read the saved tracker configuration");
  const auto saved = core::readSavedHosting(*document);
  require(saved.has_value(), ErrorCode::InvalidFormat, "Cannot read the saved tracker records");
  const auto key = hash.bytes();
  const std::string_view rawHash(reinterpret_cast<const char*>(key.data()), key.size());
  const auto selected = std::ranges::find_if(saved->records, [&](const auto& row) { return row.hash == rawHash; });
  if (selected != saved->records.end()) {
    require(!selected->duplicateIdentity, ErrorCode::Conflict, "Ambiguous saved tracker identity");
    // The Host action may update the live announce list even when a Publish row already exists.
    if (hostRequestedOnPublic && selected->status == 3 && selected->persistent == true && selected->passive == false) {
      const auto& original = current.bytes.value();
      result.emplace(ArchiveTrackerChange{original, original, true});
    }
    return {};
  }
  std::string rows = "l";
  if (const auto* list = document->find("torrents")) {
    rows.append(document->originalBytes(), list->begin + 1, list->end - list->begin - 2);
  }
  const auto dateAdded = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  rows += "d9:dateaddedi" + std::to_string(dateAdded) + "e4:hash" + bytes(rawHash)
      + "7:passivei0e10:persistenti1e5:statsd9:announcesi0e7:bytesini0e8:bytesouti0e9:completedi0e"
        "10:downloadedi0e7:scrapesi0e8:uploadedi0ee6:statusi" + (action == ArchiveTrackerAction::Host ? "2ee" : "3ee");
  require(document->replaceValue("torrents", rows + 'e').has_value(), ErrorCode::InvalidFormat,
      "Cannot add the restored torrent to the saved tracker");
  auto after = document->serialize();
  require(after.size() <= core::Limits{}.inputBytes, ErrorCode::Unsupported, "Saved tracker configuration exceeds its size limit");
  auto image = Image{digest(current.bytes), std::move(after)};
  result.emplace(ArchiveTrackerChange{current.bytes.value_or(std::string{}), image.after,
      action == ArchiveTrackerAction::Publish && hostRequestedOnPublic});
  return image;
}

void publish(StateHandle directory, const fs::path& leaf, const fs::path& temporary, const std::string& data,
    ProfileFileSnapshot current) {
  auto pending = capture(directory, temporary);
  require(!pending.bytes || *pending.bytes == data, ErrorCode::Conflict, "Archive restore staging file changed");
  if (current.bytes == data) {
    if (pending.stamp) { take(retireStateFile(directory, temporary, *pending.stamp)); }
  } else {
    StateDescriptor descriptor;
    if (!pending.stamp) {
      const auto mode = current.stamp ? stateWriteMode(*current.stamp) : 0600;
      descriptor = take(stageStateFile(directory, temporary, data, mode));
      take(syncStateFile(descriptor.get()));
      pending.stamp = take(stateStamp(descriptor.get()));
    }
    pending.releaseWitness();
    const auto* old = current.stamp ? &*current.stamp : nullptr;
    take(publishStateFile(directory, temporary, leaf, descriptor.get(), old != nullptr, &*pending.stamp, old));
  }
  take(syncStateDirectory(directory));
}

StateDescriptor openDirectory(StateHandle directory, const fs::path& leaf, std::string_view expectedId = {}) {
  const auto named = take(stateStampAt(directory, leaf));
  auto held = take(openDirectoryAt(directory, leaf));
  const auto stamp = take(stateStamp(held.get()));
  require(named && sameStateDirectory(*named, stamp) && stamp.owned
      && (expectedId.empty() || stampId(stamp) == expectedId), ErrorCode::Conflict,
      "Archive restore directory changed");
  return held;
}

void verifyFile(const ProfileFileSnapshot& snapshot, const Asset& expected, bool source) {
  require(snapshot.bytes == expected.data && snapshot.stamp && (!source || stampId(*snapshot.stamp) == expected.sourceId),
      ErrorCode::Conflict, "Archived torrent state or its copy has changed");
}

void verifySourceState(const ProfileFileSnapshot& snapshot, const Plan& plan) {
  if (plan.sourceStateDigest.empty()) {
    verifyFile(snapshot, plan.state, true);
    return;
  }
  require(snapshot.stamp && stampId(*snapshot.stamp) == plan.state.sourceId && digest(snapshot.bytes) == plan.sourceStateDigest,
      ErrorCode::Conflict, "Original torrent state changed during the archive transaction");
}

using DirectoryMap = std::map<fs::path, StateDescriptor, FilesystemPathLess>;

StateHandle parentOf(StateHandle root, const DirectoryMap& directories, const fs::path& path) {
  if (path.empty()) { return root; }
  auto parent = directories.find(path.parent_path());
  return parent == directories.end() ? InvalidStateHandle : parent->second.get();
}

fs::path nameOf(const fs::path& rootName, const fs::path& path) {
  return path.empty() ? rootName : path.filename();
}

DirectoryMap scanTree(StateHandle root, const fs::path& rootName, const std::vector<Asset>& tree, bool source,
    bool complete) {
  DirectoryMap directories;
  std::map<fs::path, std::vector<fs::path>, FilesystemPathLess> expectedNames;
  for (const auto& asset : tree) {
    if (!asset.path.empty()) { expectedNames[asset.path.parent_path()].push_back(asset.path.filename()); }
    const auto parent = parentOf(root, directories, asset.path);
    if (parent == InvalidStateHandle) { continue; }
    const auto leaf = nameOf(rootName, asset.path);
    const auto stamp = take(stateStampAt(parent, leaf));
    require(!complete || stamp.has_value(), ErrorCode::Conflict, "Archive restore auxiliary state is incomplete");
    if (!stamp) { continue; }
    if (asset.data) {
      verifyFile(capture(parent, leaf), asset, source);
    } else {
      directories.emplace(asset.path, openDirectory(parent, leaf, source ? asset.sourceId : std::string_view{}));
    }
  }
  for (const auto& [path, descriptor] : directories) {
    const auto names = take(listStateDirectoryNames(descriptor.get(), MaximumAssets + 3));
    const auto& expected = expectedNames[path];
    for (const auto& leaf : names) {
      if (leaf == "." || leaf == "..") { continue; }
      const bool staging = !source && !complete && leaf == FileTemp;
      const auto matches = [&](const auto& name) { return sameFilesystemComponent(leaf, name); };
      require(staging || std::ranges::any_of(expected, matches), ErrorCode::Conflict,
          "Unrelated file found in archived auxiliary state");
    }
  }
  if (tree.empty()) {
    require(!take(stateStampAt(root, rootName)), ErrorCode::Conflict, "An unexpected archive auxiliary directory exists");
  }
  return directories;
}

void copyTree(StateHandle active, const fs::path& hash, const std::vector<Asset>& tree) {
  auto directories = scanTree(active, hash, tree, false, false);
  for (const auto& entry : tree) {
    const auto parent = parentOf(active, directories, entry.path);
    const auto leaf = nameOf(hash, entry.path);
    if (entry.data) {
      auto current = capture(parent, leaf);
      if (current.bytes) { verifyFile(current, entry, false); }
      publish(parent, leaf, FileTemp, *entry.data, std::move(current));
    } else if (!directories.contains(entry.path)) {
      directories.emplace(entry.path, take(createDirectoryAt(parent, leaf)));
      take(syncStateDirectory(parent));
    }
  }
  static_cast<void>(scanTree(active, hash, tree, false, true));
}

void retireTree(StateHandle archive, const fs::path& hash, const std::vector<Asset>& tree) {
  auto directories = scanTree(archive, hash, tree, true, false);
  for (auto it = tree.rbegin(); it != tree.rend(); ++it) {
    const auto parent = parentOf(archive, directories, it->path);
    if (parent == InvalidStateHandle) { continue; }
    const auto leaf = nameOf(hash, it->path);
    if (it->data) {
      const auto current = capture(parent, leaf);
      if (current.stamp) {
        verifyFile(current, *it, true);
        take(retireStateFile(parent, leaf, *current.stamp));
      }
    } else if (auto owned = directories.extract(it->path); !owned.empty()) {
      const auto stamp = take(stateStamp(owned.mapped().get()));
      owned.mapped() = {};
      take(retireEmptyDirectoryAt(parent, leaf, stamp));
    }
    take(syncStateDirectory(parent));
  }
}

void retireArchiveFile(StateHandle source, const Asset& asset) {
  const auto current = capture(source, asset.path);
  if (!current.stamp) { return; }
  verifyFile(current, asset, true);
  take(retireStateFile(source, asset.path, *current.stamp));
  take(syncStateDirectory(source));
}

bool metainfoInside(const fs::path& path, const fs::path& root) {
  if (!root.is_absolute()) { return false; }
  return std::ranges::mismatch(path,root,sameFilesystemComponent).in2==root.end();
}

bool sameMetainfoPath(const fs::path& left, const fs::path& right) {
  const FilesystemPathLess less;
  if (!less(left,right)&&!less(right,left)) { return true; }
  std::error_code error;
  if (sameFilesystemComponent(left.filename(),right.filename())
      &&fs::equivalent(left.parent_path(),right.parent_path(),error)) { return true; }
  return fs::equivalent(left,right,error);
}

std::optional<fs::path> configuredMetainfoDirectory(const ProfileLease& lease) {
  const auto root=lease.directoryHandle();
  require(!take(stateStampAt(root,"biglybt.config.saving")),ErrorCode::Conflict,
      "Resolve the pending profile configuration before removing external metainfo");
  const auto source=capture(root,"biglybt.config");
  if (!source.bytes) { return {}; }
  const auto profile=core::Document::parse(*source.bytes,compatibleConfigLimits());
  require(profile&&profile->root().type==Node::Type::Dictionary,ErrorCode::InvalidFormat,
      "Cannot read the saved metainfo directory setting");
  const auto* directory=profile->find("General_sDefaultTorrent_Directory");
  if (!directory) { return {}; }
  require(directory->type==Node::Type::Bytes,ErrorCode::InvalidFormat,"Invalid saved metainfo directory");
  if (directory->bytes.empty()) { return {}; }
  auto path=platform::pathFromUtf8(directory->bytes);
  fileop::pathShape(path);
  std::error_code error;
  auto canonical=fs::canonical(path,error);
  require(!error,ErrorCode::UnsafePath,"Cannot resolve the saved metainfo directory");
  return canonical;
}

StateDescriptor openConfiguredMetainfoDirectory(const fs::path& path,std::string_view expectedId={}) {
  auto directory=take(openStatePathDirectory(path));
  const auto stamp=take(stateStamp(directory.get()));
  require(stamp.directory&&stamp.owned&&(expectedId.empty()||stampId(stamp)==expectedId),
      ErrorCode::Conflict,"Saved metainfo directory identity changed");
  return directory;
}

void protectMetainfoPayload(const fs::path& path, std::string_view saveDirectory, std::string_view saveFile={}) {
  if (saveDirectory.empty()) { return; }
  auto root=platform::pathFromUtf8(saveDirectory);
  if (!saveFile.empty()) { root/=platform::pathFromUtf8(saveFile); }
  root=root.lexically_normal();
  const auto backup=metainfoBackup(path);
  std::error_code error;
  const auto resolved=root.is_absolute()?fs::weakly_canonical(root,error):fs::path{};
  require(!metainfoInside(path,root)&&!metainfoInside(backup,root)
      &&(error||(!metainfoInside(path,resolved)&&!metainfoInside(backup,resolved))),ErrorCode::Conflict,
      "The archived metainfo file overlaps a saved payload");
}

void verifyMetainfoReferences(StateHandle root, const fs::path& path, const core::Document& catalog,
    const core::TorrentHash* movingTorrent = nullptr) {
  const auto backup=metainfoBackup(path);
  const auto matches=[&](const fs::path& candidate, const fs::path& target) {
    if (!candidate.is_absolute()) { return sameFilesystemComponent(candidate.filename(),target.filename()); }
    return sameMetainfoPath(candidate,target);
  };
  const auto protectReference=[&](std::string_view raw) {
    if (raw.empty()) { return; }
    const auto candidate=platform::pathFromUtf8(raw).lexically_normal();
    require(!matches(candidate,path)&&!matches(candidate,backup),ErrorCode::Conflict,
        "Another download references the selected archived metainfo");
  };
  const auto active=capture(root,Inventory);
  require(!take(stateStampAt(root,"downloads.config.saving")),ErrorCode::Conflict,"The library inventory is being saved");
  if (active.bytes) {
    const auto document=core::Document::parse(*active.bytes,compatibleConfigLimits());
    require(document.has_value(),ErrorCode::InvalidFormat,"The library inventory is unreadable");
    const auto library=core::readLibrary(*document);
    require(library&&library->issues.empty(),ErrorCode::InvalidFormat,"The library inventory is incomplete");
    for (const auto& row:library->downloads) {
      if (!movingTorrent || row.hash != *movingTorrent) { protectReference(row.torrentFile); }
      protectMetainfoPayload(path,row.saveDirectory,row.saveFile.value_or(""));
    }
  }
  const auto* stubs=catalog.find("stubs");
  require(stubs&&stubs->type==Node::Type::List,ErrorCode::InvalidFormat,"The archive inventory is incomplete");
  for (const auto& archiveRow:stubs->children) {
    const auto* inventory=archiveRow.find("gm");
    if (!inventory) { continue; }
    const auto read=[&](const char* name) -> std::string_view {
      const auto* field=inventory->find(name);
      return field&&field->type==Node::Type::Bytes?field->bytes:std::string_view{};
    };
    protectReference(read("torrent"));
    protectMetainfoPayload(path,read("save_dir"),read("save_file"));
  }
}

void verifyMetainfoFiles(StateHandle directory, const MetainfoRemoval& removal, bool catalogPublished) {
  const auto verify=[&](const fs::path& leaf, const std::optional<Asset>& expected) {
    const auto current=capture(directory,leaf);
    if (!current.stamp&&catalogPublished) { return; }
    if (expected) { verifyFile(current,*expected,true); }
    else { require(!current.stamp,ErrorCode::Conflict,"An unreviewed metainfo file appeared"); }
  };
  verify(removal.leaf,removal.primary);
  verify(metainfoBackup(removal.leaf),removal.backup);
}

ArchivePayloadSelection verifyPayload(const ProfileLease& lease,const Plan& plan,bool catalogPublished,
    const ArchivePayloadRecycler& recycle) {
  const auto& payload=*plan.payload;
  require(payload.files.empty()||!payload.recycle||bool(recycle),ErrorCode::Unsupported,"The operating system trash is unavailable");
  const auto profile=platform::pathFromUtf8(fileop::profilePath(lease));
  require(!within(profile,payload.root)&&!within(payload.root,profile),ErrorCode::UnsafePath,
      "Archived payload overlaps the saved profile");
  ArchivePayloadSelection named{payload.root,{}};
  for(const auto& file:payload.files){
    const auto stamp=fileop::inspect(file.path);
    if(!stamp&&catalogPublished){continue;}
    require(stamp&&stamp->links==1&&payloadStamp(*stamp)==file.stamp,ErrorCode::Conflict,
        "An archived payload file changed before removal");
    named.files.push_back({file.path,*stamp});
  }
  for (const auto& directory:payload.directories) {
    const auto stamp=inspectArchivePayloadDirectory(directory.path);
    if (stamp&&payloadDirectoryStamp(*stamp)==directory.stamp) {
      named.directories.push_back({directory.path,*stamp});
    }
  }
  for (const auto& file:payload.ignored) {
    const auto stamp=inspectIgnoredArchivePayloadFile(file.path);
    if (stamp&&payloadStamp(*stamp)==file.stamp) { named.ignored.push_back({file.path,*stamp}); }
  }
  take(verifyArchivePayloadReferences(lease,plan.hash,named));
  return named;
}

void applyPayload(const PayloadRemoval& payload,ArchivePayloadSelection& owned,const ArchivePayloadRecycler& recycle) {
  if (payload.recycle&&owned.files.size()==payload.files.size()) {
    const auto group=wholeArchivePayloadDirectory(owned);
    if (group&&recycle(payload.root)) {
      const auto current=inspectArchivePayloadDirectory(payload.root);
      require(!current||!sameStateDirectory(*current,*group),ErrorCode::Conflict,
          "The archived data directory did not move to the system trash");
      return;
    }
  }
  for(const auto& file:payload.files){
    const auto stamp=fileop::inspect(file.path);
    if(!stamp){continue;}
    require(stamp->links==1&&payloadStamp(*stamp)==file.stamp,ErrorCode::Conflict,
        "An archived payload file changed before removal");
    if(payload.recycle){
      take(recycle(file.path));
      require(!fileop::inspect(file.path),ErrorCode::Conflict,"The archived payload path still contains data");
    }else{
      fileop::erase(file.path,*stamp);
    }
  }
  removeEmptyArchivePayloadDirectories(owned);
}

void applyDiscard(const ProfileLease& lease, StateHandle root, StateHandle archive, const Plan& plan,
    DownloadArchiveRestoreObserver observer,const ArchivePayloadRecycler& recycle) {
  const auto hash = plan.hash.hex();
  require(!take(stateStampAt(root, "dlarchive.config.saving")) && !take(stateStampAt(archive, hash + ".dat.saving")),
      ErrorCode::Conflict, "Original archived state is being saved");
  auto catalog = capture(root, DownloadArchiveFile);
  verifyImage(catalog, plan.catalog);
  const auto catalogPublished = catalog.bytes == plan.catalog.after;
  const auto primary = capture(archive, plan.state.path);
  if (!catalogPublished || primary.stamp) { verifyFile(primary, plan.state, true); }
  const auto backup = capture(archive, hash + ".dat.bak");
  if (plan.sourceBackup && (!catalogPublished || backup.stamp)) { verifyFile(backup, *plan.sourceBackup, true); }
  require(plan.sourceBackup || !backup.stamp, ErrorCode::Conflict, "Archived entry gained an unplanned state backup");
  static_cast<void>(scanTree(archive, hash, plan.auxiliary, true, !catalogPublished));
  const auto metainfoDirectory=[&](bool published) {
    const auto& removal=*plan.metainfo;
    auto path=platform::pathFromUtf8(fileop::profilePath(lease))/"torrents";
    if (removal.configuredDirectory) {
      const auto current=configuredMetainfoDirectory(lease);
      require(current&&sameMetainfoPath(*current,*removal.configuredDirectory),ErrorCode::Conflict,
          "Saved metainfo directory setting changed during archive removal");
      path=*removal.configuredDirectory;
    }
    auto directory=removal.configuredDirectory?openConfiguredMetainfoDirectory(path,removal.directoryId)
        :openDirectory(root,"torrents",removal.directoryId);
    verifyMetainfoFiles(directory.get(),removal,published);
    const auto after=core::Document::parse(plan.catalog.after,compatibleConfigLimits());
    require(after.has_value(),ErrorCode::InvalidFormat,"The archive inventory is unreadable");
    verifyMetainfoReferences(root,path/removal.leaf,*after);
    return directory;
  };
  if (plan.metainfo) {
    static_cast<void>(metainfoDirectory(catalogPublished));
  }
  if(plan.payload){verifyPayload(lease,plan,catalogPublished,recycle);}

  publish(root, DownloadArchiveFile, CatalogTemp, plan.catalog.after, std::move(catalog));
  if (observer) { observer(DownloadArchiveRestoreStage::CatalogPublished); }
  const auto namedArchive = take(stateStampAt(root, "dlarchive"));
  require(namedArchive && stampId(*namedArchive) == plan.archiveId
      && capture(root, DownloadArchiveFile).bytes == plan.catalog.after, ErrorCode::Conflict,
      "Archive catalog changed before removing archived state");
  if(plan.payload){
    auto owned=verifyPayload(lease,plan,true,recycle);
    applyPayload(*plan.payload,owned,recycle);
  }
  if (plan.metainfo) {
    const auto directory=metainfoDirectory(true);
    if (plan.metainfo->primary) { retireArchiveFile(directory.get(),*plan.metainfo->primary); }
    if (plan.metainfo->backup) { retireArchiveFile(directory.get(),*plan.metainfo->backup); }
  }
  retireArchiveFile(archive, plan.state);
  if (plan.sourceBackup) { retireArchiveFile(archive, *plan.sourceBackup); }
  retireTree(archive, hash, plan.auxiliary);
}

void apply(const ProfileLease& lease, const Plan& plan, DownloadArchiveRestoreObserver observer,
    const ArchivePayloadRecycler& recycle) {
  const auto root = lease.directoryHandle();
  require(stampId(take(stateStamp(root))) == plan.profileId, ErrorCode::Conflict, "Archive restore journal belongs to another profile");
  const auto archive = openDirectory(root, "dlarchive", plan.archiveId);
  if (plan.operation == Operation::Discard) {
    applyDiscard(lease, root, archive.get(), plan, observer,recycle);
    return;
  }
  const auto active = openDirectory(root, "active", plan.activeId);
  const bool exporting = plan.operation == Operation::Export;
  const auto source = exporting ? active.get() : archive.get();
  const auto destination = exporting ? archive.get() : active.get();
  const auto hash = plan.hash.hex();
  for (const auto* leaf : {"downloads.config.saving", "dlarchive.config.saving"}) {
    require(!take(stateStampAt(root, leaf)), ErrorCode::Conflict, "Original configuration recovery appeared during archive restore");
  }
  for (const auto& leaf : {hash + ".dat.saving", std::string("cache.dat.saving"), std::string("cache.dat.bak.saving")}) {
    require(!take(stateStampAt(active.get(), leaf)), ErrorCode::Conflict, "Original state recovery appeared during archive restore");
  }
  for (const auto& suffix : {".dat.bak", ".dat.saving"}) {
    require(!take(stateStampAt(destination, hash + suffix)), ErrorCode::Conflict, "Archive transaction destination has unresolved state");
  }
  auto inventory = capture(root, Inventory);
  auto catalog = capture(root, DownloadArchiveFile);
  verifyImage(inventory, plan.inventory);
  verifyImage(catalog, plan.catalog);
  const bool inventoryPublished = inventory.bytes == plan.inventory.after;
  const bool catalogPublished = catalog.bytes == plan.catalog.after;
  const bool firstPublished = exporting ? catalogPublished : inventoryPublished;
  const bool lastPublished = exporting ? inventoryPublished : catalogPublished;
  require(!lastPublished || firstPublished, ErrorCode::Conflict, "Archive transaction metadata appeared out of order");
  if (plan.tags) {
    require(!take(stateStampAt(root, "tag.config.saving")), ErrorCode::Conflict, "Original tag configuration recovery appeared");
    const auto tags = capture(root, TagsConfiguration);
    verifyImage(tags, *plan.tags);
    require(!lastPublished || tags.bytes == plan.tags->after, ErrorCode::Conflict, "Archived torrent disappeared before tag restoration");
  }
  if (plan.categories) {
    require(!hasPendingCategoryDeletion(lease) && !take(stateStampAt(root, "categories.config.new"))
        && !take(stateStampAt(root, "categories.config.saving")), ErrorCode::Conflict,
        "Original category recovery appeared during archive restore");
    const auto categories = capture(root, CategoriesConfiguration);
    require(categories.bytes || !take(stateStampAt(root, "categories.config.bak")), ErrorCode::Conflict,
        "Category definitions require backup recovery");
    verifyImage(categories, *plan.categories);
    const bool originallyPublished = plan.categories->beforeDigest == fileop::digest(plan.categories->after);
    require((!lastPublished || categories.bytes == plan.categories->after) &&
        (categories.bytes != plan.categories->after || firstPublished || originallyPublished), ErrorCode::Conflict,
        "Archive categories were published out of order");
  }
  if (plan.tracker) {
    require(!take(stateStampAt(root, "tracker.config.saving")), ErrorCode::Conflict, "Original tracker configuration recovery appeared");
    const auto tracker = capture(root, TrackerConfiguration);
    verifyImage(tracker, *plan.tracker);
    require((!lastPublished || tracker.bytes == plan.tracker->after) &&
        (tracker.bytes != plan.tracker->after || firstPublished), ErrorCode::Conflict,
        "Archived tracker record was published out of order");
  }
  if (exporting) {
    const auto oldBackup = capture(source, hash + ".dat.bak");
    if (plan.sourceBackup && (!lastPublished || oldBackup.stamp)) { verifyFile(oldBackup, *plan.sourceBackup, true); }
    require(plan.sourceBackup || !oldBackup.stamp, ErrorCode::Conflict, "Original source gained an unplanned backup");
    for (const auto& [leaf, image] : plan.cache) { verifyImage(capture(active.get(), leaf), image); }
  }
  const auto original = capture(source, plan.state.path);
  if (!lastPublished || original.stamp) { verifySourceState(original, plan); }
  static_cast<void>(scanTree(source, hash, plan.auxiliary, true, !lastPublished));
  auto copy = capture(destination, plan.state.path);
  if (copy.stamp || firstPublished) { verifyFile(copy, plan.state, false); }
  static_cast<void>(scanTree(destination, hash, plan.auxiliary, false, firstPublished));
  publish(destination, plan.state.path, StateTemp, *plan.state.data, std::move(copy));
  if (!firstPublished) { copyTree(destination, hash, plan.auxiliary); }
  if (observer) { observer(DownloadArchiveRestoreStage::StatePublished); }
  const auto writeInventory = [&] {
    auto current = capture(root, Inventory);
    verifyImage(current, plan.inventory);
    publish(root, Inventory, InventoryTemp, plan.inventory.after, std::move(current));
    if (observer) { observer(DownloadArchiveRestoreStage::InventoryPublished); }
  };
  const auto writeCatalog = [&] {
    auto current = capture(root, DownloadArchiveFile);
    verifyImage(current, plan.catalog);
    publish(root, DownloadArchiveFile, CatalogTemp, plan.catalog.after, std::move(current));
    if (observer) { observer(DownloadArchiveRestoreStage::CatalogPublished); }
  };
  if (exporting) {
    writeCatalog();
    writeInventory();
    for (const auto& [leaf, image] : plan.cache) {
      auto current = capture(active.get(), leaf);
      verifyImage(current, image);
      publish(active.get(), leaf, leaf == "cache.dat" ? CacheTemp : CacheBackupTemp, image.after, std::move(current));
    }
  } else {
    writeInventory();
    if (plan.tags) {
      auto current = capture(root, TagsConfiguration);
      verifyImage(current, *plan.tags);
      publish(root, TagsConfiguration, TagsTemp, plan.tags->after, std::move(current));
      if (observer) { observer(DownloadArchiveRestoreStage::TagsPublished); }
    }
    if (plan.categories) {
      auto current = capture(root, CategoriesConfiguration);
      verifyImage(current, *plan.categories);
      publish(root, CategoriesConfiguration, CategoriesTemp, plan.categories->after, std::move(current));
      if (observer) { observer(DownloadArchiveRestoreStage::CategoriesPublished); }
    }
    if (plan.tracker) {
      auto current = capture(root, TrackerConfiguration);
      verifyImage(current, *plan.tracker);
      publish(root, TrackerConfiguration, TrackerTemp, plan.tracker->after, std::move(current));
      if (observer) { observer(DownloadArchiveRestoreStage::TrackerPublished); }
    }
    writeCatalog();
  }
  verifyFile(capture(destination, plan.state.path), plan.state, false);
  const auto inventoryAfter = capture(root, Inventory);
  const auto catalogAfter = capture(root, DownloadArchiveFile);
  require(inventoryAfter.bytes == plan.inventory.after && catalogAfter.bytes == plan.catalog.after, ErrorCode::Conflict,
      "Restored archive or library changed before retiring archived state");
  if (plan.tags) {
    require(capture(root, TagsConfiguration).bytes == plan.tags->after, ErrorCode::Conflict,
        "Restored manual tags changed before retiring archived state");
  }
  if (plan.categories) {
    require(capture(root, CategoriesConfiguration).bytes == plan.categories->after, ErrorCode::Conflict,
        "Restored categories changed before retiring archived state");
  }
  if (plan.tracker) {
    require(capture(root, TrackerConfiguration).bytes == plan.tracker->after, ErrorCode::Conflict,
        "Restored tracker records changed before retiring archived state");
  }
  static_cast<void>(scanTree(destination, hash, plan.auxiliary, false, true));
  const auto retired = capture(source, plan.state.path);
  if (retired.stamp) {
    verifySourceState(retired, plan);
    take(retireStateFile(source, plan.state.path, *retired.stamp));
    take(syncStateDirectory(source));
  }
  if (plan.sourceBackup) { retireArchiveFile(source, *plan.sourceBackup); }
  retireTree(source, hash, plan.auxiliary);
}

Plan makePlan(const ProfileLease& lease, DownloadArchiveRestoreEdits edits) {
  auto& source = edits.source;
  const auto hash = source.identity.originalKey;
  auto previous = edits.stateAfter ? digest(source.state.bytes) : std::string{};
  auto state = edits.stateAfter ? std::move(edits.stateAfter) : std::move(source.state.bytes);
  Plan plan{hash, stampId(take(stateStamp(lease.directoryHandle()))), stampId(edits.activeDirectoryStamp),
      stampId(source.archiveDirectoryStamp),
      {edits.inventory ? fileop::digest(edits.inventory->document().originalBytes()) : std::string{}, std::move(edits.inventoryAfter)},
      {fileop::digest(source.configuration.document().originalBytes()), std::move(edits.archiveAfter)},
      {hash.hex() + ".dat", stampId(*source.state.stamp), std::move(state)}, {}, Operation::Restore, std::move(previous), {}, {}, {}};
  for (auto& entry : source.auxiliary) {
    plan.auxiliary.push_back({std::move(entry.relativePath), stampId(entry.stamp),
        entry.file ? std::move(entry.file->bytes) : std::nullopt});
  }
  return plan;
}

Plan makeExportPlan(const ProfileLease& lease, DownloadArchiveExportEdits edits, StateStamp archive) {
  const auto hash = edits.record.identity.originalKey;
  Plan plan{hash, stampId(take(stateStamp(lease.directoryHandle()))), stampId(edits.activeDirectoryStamp), stampId(archive),
      {fileop::digest(edits.inventory.document().originalBytes()), std::move(edits.inventoryAfter)},
      {edits.catalog ? fileop::digest(edits.catalog->document().originalBytes()) : std::string{}, std::move(edits.catalogAfter)},
      {hash.hex() + ".dat", stampId(*edits.activeState.stamp), std::move(edits.record.state)}, {}, Operation::Export,
      digest(edits.activeState.bytes), {}, {}, {}};
  if (edits.activeBackup.stamp) {
    plan.sourceBackup = Asset{hash.hex() + ".dat.bak", stampId(*edits.activeBackup.stamp), std::move(edits.activeBackup.bytes)};
  }
  for (auto& edit : edits.caches) {
    plan.cache.emplace(std::move(edit.leaf), Image{digest(edit.source.bytes), std::move(edit.after)});
  }
  for (auto& entry : edits.auxiliary) {
    plan.auxiliary.push_back({std::move(entry.relativePath), stampId(entry.stamp),
        entry.file ? std::move(entry.file->bytes) : std::nullopt});
  }
  return plan;
}

std::optional<MetainfoRemoval> prepareMetainfoRemoval(const ProfileLease& lease,
    const DownloadArchiveRestoreSource& archive, const std::string& catalogAfter) {
  const auto& inventory=archive.inventoryRow;
  const auto read=[&](const char* name) -> std::string_view {
    const auto* field=inventory.find(name);
    return field&&field->type==Node::Type::Bytes?field->bytes:std::string_view{};
  };
  const auto raw=read("torrent");
  if (raw.empty()) { return {}; }
  const auto profile=platform::pathFromUtf8(fileop::profilePath(lease));
  const auto path=platform::pathFromUtf8(raw);
  fileop::pathShape(path);
  const auto hash=archive.identity.originalKey;
  const auto state=profile/"active"/(hash.hex()+".dat");
  if (sameMetainfoPath(path,state)||sameMetainfoPath(path,metainfoBackup(state))) { return {}; }
  std::optional<fs::path> external;
  if (!sameMetainfoPath(path.parent_path(),profile/"torrents")) {
    external=configuredMetainfoDirectory(lease);
    require(external&&sameMetainfoPath(path.parent_path(),*external),ErrorCode::Unsupported,
        "The saved .torrent file is outside the configured metainfo directories");
  }
  validateMetainfoLeaf(path.filename());
  protectMetainfoPayload(path,read("save_dir"),read("save_file"));
  const auto catalog=core::Document::parse(catalogAfter,compatibleConfigLimits());
  require(catalog.has_value(),ErrorCode::InvalidFormat,"The archive inventory is unreadable");
  const auto root=lease.directoryHandle();
  verifyMetainfoReferences(root,path,*catalog);
  if (!external&&!take(stateStampAt(root,"torrents"))) { return {}; }
  const auto directory=external?openConfiguredMetainfoDirectory(*external):openDirectory(root,"torrents");
  const auto captureAsset=[&](const fs::path& leaf) -> std::optional<Asset> {
    auto current=capture(directory.get(),leaf);
    if (!current.stamp) { return {}; }
    Asset asset{leaf,stampId(*current.stamp),std::move(current.bytes)};
    validateMetainfo(asset,leaf,hash);
    return asset;
  };
  auto result=MetainfoRemoval{path.filename(),stampId(take(stateStamp(directory.get()))),
      captureAsset(path.filename()),captureAsset(metainfoBackup(path.filename())),std::move(external)};
  return result;
}

Plan makeDiscardPlan(const ProfileLease& lease, DownloadArchiveDiscardEdits edits, bool deleteMetainfo,
    bool deletePayload,const ArchivePayloadRecycler& recycle,std::stop_token stop) {
  auto& source = edits.source;
  const auto hash = source.identity.originalKey;
  auto metainfo=deleteMetainfo?prepareMetainfoRemoval(lease,source,edits.archiveAfter):std::nullopt;
  Plan plan{hash, stampId(take(stateStamp(lease.directoryHandle()))), {}, stampId(source.archiveDirectoryStamp), {},
      {fileop::digest(source.configuration.document().originalBytes()), std::move(edits.archiveAfter)},
      {hash.hex() + ".dat", stampId(*source.state.stamp), {}}, {}, Operation::Discard, {}, {}, {}, {}};
  plan.metainfo=std::move(metainfo);
  if(deletePayload){
    auto selection=take(selectArchivePayload(lease,source,stop));
    take(verifyArchivePayloadReferences(lease,hash,selection,stop));
    if (!selection.files.empty()||!selection.directories.empty()||!selection.ignored.empty()) {
      const auto recycleEnabled=!selection.files.empty()&&take(payloadRecyclePreference(lease,stop));
      require(!recycleEnabled||bool(recycle),ErrorCode::Unsupported,"The operating system trash is unavailable");
      PayloadRemoval removal{std::move(selection.root),recycleEnabled,{}};
      for(auto& file:selection.files){removal.files.push_back({std::move(file.path),payloadStamp(file.stamp)});}
      for (auto& directory:selection.directories) {
        removal.directories.push_back({std::move(directory.path),payloadDirectoryStamp(directory.stamp)});
      }
      for (auto& file:selection.ignored) {
        removal.ignored.push_back({std::move(file.path),payloadStamp(file.stamp)});
      }
      plan.payload=std::move(removal);
    }
  }
  plan.state.data=std::move(source.state.bytes);
  if (edits.backup.stamp) {
    plan.sourceBackup = Asset{hash.hex() + ".dat.bak", stampId(*edits.backup.stamp), std::move(edits.backup.bytes)};
  }
  for (auto& entry : source.auxiliary) {
    plan.auxiliary.push_back({std::move(entry.relativePath), stampId(entry.stamp),
        entry.file ? std::move(entry.file->bytes) : std::nullopt});
  }
  return plan;
}

ConfigFile restoredInventory(const ProfileLease& lease) {
  auto inventory = take(ConfigFile::load(lease, Inventory));
  require(inventory.recoverySource() == RecoverySource::Primary, ErrorCode::Conflict, "Restored library needs recovery before a file action");
  return inventory;
}

struct RestoredRow {
  core::SavedDownload saved;
  const Node& original;
};

RestoredRow restoredDownloadRow(const core::Document& inventory, const core::TorrentHash& hash) {
  const auto library = core::readLibrary(inventory);
  require(library && library->issues.empty(), ErrorCode::InvalidFormat, "Cannot read the restored library for a file action");
  const auto selected = [&](const core::SavedDownload& row) { return row.hash == hash; };
  const auto row = std::ranges::find_if(library->downloads, selected);
  require(row != library->downloads.end() && std::find_if(std::next(row), library->downloads.end(), selected) == library->downloads.end(),
      ErrorCode::Conflict, "The restored torrent no longer identifies one saved row");
  const auto& original = library->legacyMap ? inventory.root().children.at(row->sourceIndex * 2 + 1)
      : inventory.find("downloads")->children.at(row->sourceIndex);
  return {*row, original};
}

std::vector<compat::FilePolicy> restoredFilePolicies(const ProfileLease& lease, const core::TorrentHash& hash) {
  auto store = take(TorrentStateStore::open(lease));
  const auto state = take(store.load(lease, hash));
  require(!state.recoveredBackup(), ErrorCode::Conflict, "Restored file selection needs the current primary torrent state");
  const auto layout = take(readOriginalLayout(lease, state.document()));
  const auto inventory = restoredInventory(lease);
  const auto row = restoredDownloadRow(inventory.document(), hash);
  auto policies = compat::originalFilePolicy(row.original, layout.files.size());
  require(policies.has_value(), ErrorCode::InvalidFormat, "Cannot read the restored file selection");
  return std::move(*policies);
}

void runArchiveFileAction(const ProfileLease& lease, const core::TorrentHash& hash, const ArchiveFileAction& step) {
  const auto recovery = step.selection.transform([&](bool skipped) {
    return ArchiveFileSelection{step.index, {skipped, step.priority}};
  });
  if (take(isOriginalSelectionGroupPending(lease))) {
    require(recovery.has_value(), ErrorCode::Conflict, "A storage conversion conflicts with the archive priority action");
    take(recoverArchiveSelectionGroup(lease, hash, *recovery));
    return;
  }
  if (hasPendingFileOperation(lease)) {
    require(recovery.has_value(), ErrorCode::Conflict, "A file operation conflicts with the archive priority action");
    take(recoverArchiveFileSelection(lease, hash, *recovery));
    return;
  }

  auto policies = restoredFilePolicies(lease, hash);
  require(step.index < policies.size(), ErrorCode::Conflict, "Restored file action index changed");
  auto& selected = policies[step.index];
  if (!step.selection) {
    if (!selected.skipped) {
      selected.priority = step.priority;
      take(setFilePolicies(lease, hash, policies));
    }
    return;
  }
  selected = recovery->policy;
  std::vector<std::uint8_t> changed(policies.size());
  changed[step.index] = 1;
  take(setFilePolicies(lease, hash, policies, FileSelectionIntent{changed, *step.selection}));
}

#include "download_archive_metainfo_move.inc"

void applyArchiveFileMapping(const ProfileLease& lease,const core::TorrentHash& hash,std::size_t index,
    const fs::path& source,const fs::path& target,bool singleFile,const std::optional<fs::path>& saveRootName={}) {
  if (source==target) { return; }
  const auto existing=fileop::inspect(target);
  const auto kind=existing&&!fileop::isOwnedPayloadAlias(source,fileop::inspect(source),target,existing)
      ? FileOperationKind::RetargetFile : FileOperationKind::MoveFile;
  FileOperationRequest request{hash,kind};
  request.fileIndex=index;
  request.fileDestination=target;
  request.updateSingleFileSaveRoot=singleFile;
  request.saveRootName=saveRootName;
  auto prepared=take(prepareFileOperation(lease,request));
  const auto approval=take(confirmFileOperation(prepared,prepared.preview().approvalScopeDigest,false));
  static_cast<void>(take(applyFileOperation(lease,std::move(prepared),approval)));
}

void runArchiveFilePathAction(const ProfileLease& lease, const core::TorrentHash& hash, const ArchiveFilePathAction& step) {
  require(!hasPendingMetainfoMove(lease.directoryHandle()) && !hasPendingOriginalCompaction(lease), ErrorCode::Conflict,
      "Another storage transaction conflicts with the archive file path");
  require(!step.destination.contains('\0'), ErrorCode::UnsafePath, "Invalid archive file path");
  auto target = platform::pathFromUtf8(step.destination).make_preferred();
  fileop::pathShape(target);
  auto store = take(TorrentStateStore::open(lease));
  const auto state = take(store.load(lease, hash));
  require(!state.recoveredBackup(), ErrorCode::Conflict, "Restored file path needs the current primary torrent state");
  const auto layout = take(readOriginalLayout(lease, state.document()));
  require(step.index < layout.files.size() && !layout.files[step.index].padding,
      ErrorCode::Conflict, "Restored file path index changed");
  if (hasPendingFileOperation(lease)) {
    take(recoverArchiveFileMapping(lease, hash, step.index, target, !layout.multifile));
    return;
  }
  const auto saved = restoredDownloadRow(restoredInventory(lease).document(), hash).saved;
  const auto root = take(resolveOriginalSaveRoot(saved, layout));
  const auto paths = take(readOriginalFileMapping(root, layout, state.document().find("attributes")));
  applyArchiveFileMapping(lease,hash,step.index,paths[step.index],target,!layout.multifile);
}

void runArchiveDataRename(const ProfileLease& lease,const core::TorrentHash& hash,const ArchiveDataRename& step) {
  require(!hasPendingMetainfoMove(lease.directoryHandle())&&!hasPendingOriginalCompaction(lease),ErrorCode::Conflict,
      "Another storage transaction conflicts with the archive save name");
  const auto leaf=platform::pathFromUtf8(step.name);
  require(!leaf.empty()&&leaf==leaf.filename()&&leaf!="."&&leaf!="..",ErrorCode::UnsafePath,"Invalid archive save name");
  if (hasPendingFileOperation(lease)) {
    take(recoverArchiveDataRename(lease,hash,leaf));
    return;
  }
  const auto store=take(TorrentStateStore::open(lease));
  const auto state=take(store.load(lease,hash));
  require(!state.recoveredBackup(),ErrorCode::Conflict,"Restored save name requires the primary torrent state");
  const auto layout=take(readOriginalLayout(lease,state.document()));
  const auto saved=restoredDownloadRow(restoredInventory(lease).document(),hash).saved;
  const auto root=take(resolveOriginalSaveRoot(saved,layout));
  const auto parent=platform::pathFromUtf8(root.saveDirectory);
  if (!layout.multifile) {
    const auto* attributes=state.document().find("attributes");
    const auto paths=take(readOriginalFileMapping(root,layout,attributes));
    const auto& source=paths.front();
    const auto target=originalRenamedFile(source,leaf,attributes);
    fileop::pathShape(target);
    applyArchiveFileMapping(lease,hash,0,source,target,true,leaf);
    return;
  }
  if (step.name==*root.saveFile) { return; }
  FileOperationRequest request{hash,FileOperationKind::Relocate,parent};
  request.saveRootName=leaf;
  auto prepared=take(prepareFileOperation(lease,request));
  const auto approval=take(confirmFileOperation(prepared,prepared.preview().approvalScopeDigest,false));
  static_cast<void>(take(applyFileOperation(lease,std::move(prepared),approval)));
}

std::optional<Error> runArchiveTagMove(const ProfileLease& lease, const TagMoveJournal& moves,
    DownloadArchiveRestoreObserver observer) {
  const auto root = lease.directoryHandle();
  try {
    const auto& action = moves.steps[moves.next];
    if (const auto* file = std::get_if<ArchiveFileAction>(&action)) {
      require(!hasPendingMetainfoMove(root), ErrorCode::Conflict, "A metainfo move conflicts with the archive file selection");
      runArchiveFileAction(lease, moves.hash, *file);
      return std::nullopt;
    }
    if (const auto* file = std::get_if<ArchiveFilePathAction>(&action)) {
      runArchiveFilePathAction(lease, moves.hash, *file);
      return std::nullopt;
    }
    if (const auto* rename=std::get_if<ArchiveMetainfoRename>(&action)) {
      require(!hasPendingFileOperation(lease)&&!hasPendingOriginalCompaction(lease),ErrorCode::Conflict,
          "An unrelated payload operation conflicts with the archive metainfo rename");
      return runMetainfoMove(lease,moves.hash,{},observer,MetainfoRenameIntent{rename->stem,moves.next});
    }
    if (const auto* rename=std::get_if<ArchiveDataRename>(&action)) {
      runArchiveDataRename(lease,moves.hash,*rename);
      return std::nullopt;
    }
    const auto& step = std::get<ArchiveTagMove>(action);
    require(!hasPendingOriginalCompaction(lease), ErrorCode::Conflict, "A storage conversion conflicts with the archive tag move");
    const auto& destination = step.directory;
    require(!destination.contains('\0'), ErrorCode::UnsafePath, "Invalid saved tag move path");
    const auto target = platform::pathFromUtf8(destination);
    fileop::pathShape(target);
    if (step.metainfo) {
      require(!hasPendingFileOperation(lease), ErrorCode::Conflict, "A data relocation conflicts with the archive metainfo move");
      return runMetainfoMove(lease, moves.hash, target, observer);
    }
    require(!hasPendingMetainfoMove(root), ErrorCode::Conflict, "An unrelated metainfo move conflicts with the archive data move");
    if (hasPendingFileOperation(lease)) {
      take(recoverArchiveTagRelocation(lease, moves.hash, target));
      return std::nullopt;
    }
    const auto saved = restoredDownloadRow(restoredInventory(lease).document(), moves.hash).saved;
    const auto source = platform::pathFromUtf8(saved.saveDirectory);
    if (source == target) { return std::nullopt; }
    const auto profile = platform::pathFromUtf8(fileop::profilePath(lease));
    require(!within(profile, target), ErrorCode::UnsafePath, "The saved tag move destination is inside the profile");
    if (fileop::directory(target, false, true).get() == InvalidStateHandle) {
      require(saved.saveFile.has_value(), ErrorCode::Unsupported, "Cannot create the tag destination without a resolved save name");
      const auto name = platform::pathFromUtf8(*saved.saveFile);
      require(!name.empty() && name == name.filename() && name != "." && name != "..", ErrorCode::UnsafePath, "The original save name is unsafe");
      require(!within(source / name, target) && !within(target / name, source / name), ErrorCode::UnsafePath,
          "The saved tag move overlaps the original data");
      static_cast<void>(fileop::directory(target, true));
    }
    auto prepared = take(prepareFileOperation(lease, {moves.hash, FileOperationKind::Relocate, target}));
    const auto approval = take(confirmFileOperation(prepared, prepared.preview().approvalScopeDigest, false));
    static_cast<void>(take(applyFileOperation(lease, std::move(prepared), approval)));
    return std::nullopt;
  } catch (const Error& error) {
    if (hasPendingFileOperation(lease) || hasPendingMetainfoMove(root) || hasPendingOriginalCompaction(lease)) { throw; }
    return error;
  } catch (const fileop::Failure& failure) {
    if (hasPendingFileOperation(lease) || hasPendingMetainfoMove(root) || hasPendingOriginalCompaction(lease)) { throw; }
    return failure.error;
  } catch (const fs::filesystem_error&) {
    if (hasPendingFileOperation(lease) || hasPendingMetainfoMove(root) || hasPendingOriginalCompaction(lease)) { throw; }
    return Error{ErrorCode::UnsafePath, "Invalid saved tag move directory"};
  }
}

void finishTagMoves(const ProfileLease& lease, TagMoveJournal moves, DownloadArchiveRestoreObserver observer,
    std::vector<Error>* warnings = nullptr) {
  const auto root = lease.directoryHandle();
  require(stampId(take(stateStamp(root))) == moves.profileId, ErrorCode::Conflict, "Archive tag moves belong to another profile");
  auto encoded = encodeTagMoveJournal(moves);
  retireCompletedMetainfoRename(lease,moves);
  while (moves.next < moves.steps.size()) {
    auto before = capture(root, Journal);
    require(before.bytes == encoded, ErrorCode::Conflict, "Archive tag move journal changed");
    const auto failure = runArchiveTagMove(lease, moves, observer);
    if (failure && warnings) { warnings->push_back(*failure); }
    if (!failure && observer) { observer(DownloadArchiveRestoreStage::TagMoveCompleted); }
    ++moves.next;
    encoded = encodeTagMoveJournal(moves);
    publish(root, Journal, JournalTemp, encoded, std::move(before));
    retireCompletedMetainfoRename(lease,moves,observer);
  }
  const auto completed = capture(root, Journal);
  require(completed.bytes == encoded && completed.stamp && !hasPendingFileOperation(lease) && !hasPendingMetainfoMove(root) &&
      !hasPendingOriginalCompaction(lease), ErrorCode::Conflict,
      "Archive tag moves are not ready to retire");
  take(retireStateFile(root, Journal, *completed.stamp));
  take(syncStateDirectory(root));
}

void finish(const ProfileLease& lease, const Plan& plan, const std::string& encoded, DownloadArchiveRestoreObserver observer,
    const ArchivePayloadRecycler& recycle = {}, std::vector<Error>* warnings = nullptr) {
  const auto root = lease.directoryHandle();
  auto journal = capture(root, Journal);
  require(journal.bytes == encoded, ErrorCode::Conflict, "Archive restore journal changed");
  require(!hasPendingMetainfoMove(root), ErrorCode::Conflict, "An unrelated metainfo move conflicts with the archive operation");
  require(plan.tracker || !take(stateStampAt(root, TrackerTemp)), ErrorCode::Conflict,
      "An unrelated tracker staging file conflicts with the archive operation");
  require(plan.categories || !take(stateStampAt(root, CategoriesTemp)), ErrorCode::Conflict,
      "An unrelated category staging file conflicts with the archive operation");
  if (!plan.tagMoves.empty()) {
    require(!hasPendingFileOperation(lease) && !hasPendingOriginalCompaction(lease), ErrorCode::Conflict,
        "An unrelated file operation conflicts with archive restoration");
  }
  apply(lease, plan, observer,recycle);
  auto current = capture(root, Journal);
  require(journal.matches(current) && current.stamp, ErrorCode::Conflict, "Archive restore journal changed after publication");
  if (!plan.tagMoves.empty()) {
    journal.releaseWitness();
    TagMoveJournal moves{plan.hash, plan.profileId, plan.tagMoves};
    publish(root, Journal, JournalTemp, encodeTagMoveJournal(moves), std::move(current));
    if (observer) { observer(DownloadArchiveRestoreStage::TagMovesReady); }
    finishTagMoves(lease, std::move(moves), observer, warnings);
    return;
  }
  take(retireStateFile(root, Journal, *current.stamp));
  take(syncStateDirectory(root));
}

void commit(const ProfileLease& lease, const Plan& plan, std::stop_token stop, DownloadArchiveRestoreObserver observer,
    const ArchivePayloadRecycler& recycle = {}, std::vector<Error>* warnings = nullptr) {
  const auto encoded = encode(plan);
  require(encoded.size() <= compatibleConfigLimits().inputBytes, ErrorCode::Unsupported, "Archive intent exceeds its byte limit");
  static_cast<void>(decode(encoded));
  require(!stop.stop_requested(), ErrorCode::Cancelled, "Archive operation cancelled");
  publish(lease.directoryHandle(), Journal, JournalTemp, encoded, {});
  if (observer) { observer(DownloadArchiveRestoreStage::JournalSynced); }
  finish(lease, plan, encoded, observer,recycle,warnings);
}
} // namespace

void detail::restoreRelocatedArchiveMetainfo(const ProfileLease& lease, DownloadArchiveRestoreSource& source) try {
  const auto* saved = source.inventoryRow.find("torrent");
  if (!saved || saved->type != core::Node::Type::Bytes || saved->bytes.empty()
      || saved->bytes.find('\0') != std::string_view::npos) { return; }
  const auto original = platform::pathFromUtf8(saved->bytes);
  if (!original.is_absolute()) { return; }
  const auto leaf = original.filename();
  validateMetainfoLeaf(leaf);
  std::error_code error;
  if (fs::exists(original, error) || error) { return; }
  const auto directory = configuredMetainfoDirectory(lease);
  if (!directory) { return; }
  const auto held = openConfiguredMetainfoDirectory(*directory);
  const auto candidate = capture(held.get(), leaf);
  if (!candidate.bytes) { return; }
  const auto document = EncodedDocument::parse(*candidate.bytes, compatibleConfigLimits());
  if (!document) { return; }
  const auto identity = digestOriginalTorrentIdentity(document->document());
  if (!identity || identity->full != source.identity.full || identity->selected != source.identity.selected
      || !validateOriginalTorrentKey(*identity, source.identity.originalKey) || !candidate.stillHeld()) { return; }
  const auto path = platform::pathToUtf8(*directory / leaf);
  require(source.inventoryRow.replaceValue("torrent", std::to_string(path.size()) + ':' + path).has_value(),
      ErrorCode::InvalidFormat, "Cannot save the relocated archive metainfo path");
} catch (const Error&) {
  // The active state contains metainfo. An unreadable optional backup path must
  // leave the original inventory path intact and allow restoration to proceed.
} catch (const fileop::Failure&) {
} catch (const fs::filesystem_error&) {
}

std::expected<void, Error> restoreArchivedDownload(const ProfileLease& lease, const core::TorrentHash& hash,
    std::stop_token stop, DownloadArchiveRestoreObserver observer, const TagManagerStartupMode* tagMode,
    bool markRestored, std::optional<ArchiveLifecycleStart>* lifecycleStart, std::vector<Error>* tagWarnings,
    std::optional<ArchiveTrackerChange>* trackerChange,std::vector<core::ArchiveNotification>* notifications) try {
  if (tagWarnings) { tagWarnings->clear(); }
  if (trackerChange) { trackerChange->reset(); }
  if (notifications) { notifications->clear(); }
  auto access = take(lease.sourceAccess(true, stop));
  require(!hasPendingArchiveRestore(lease), ErrorCode::Conflict, "Recover the interrupted archive restoration first");
  auto edits = take(detail::prepareDownloadArchiveRestore(lease, hash, tagMode, markRestored, lifecycleStart != nullptr, stop));
  auto tagEdit = std::move(edits.tags);
  const auto start = edits.start;
  auto plan = makePlan(lease, std::move(edits));
  std::optional<ArchiveTrackerChange> tracker;
  if (tagEdit) {
    if (tagWarnings) { *tagWarnings = std::move(tagEdit->warnings); }
    plan.tags = Image{tagEdit->original ? fileop::digest(tagEdit->original->document().originalBytes()) : std::string{},
        std::move(tagEdit->after)};
    if (tagEdit->categories) {
      plan.categories = Image{digest(tagEdit->categories->before), std::move(tagEdit->categories->after)};
    }
    plan.tagMoves = std::move(tagEdit->actions);
    const bool hostRequested = std::ranges::find(tagEdit->tracker, ArchiveTrackerAction::Host) != tagEdit->tracker.end();
    const auto canHost = [&] {
      if (!hostRequested) { return false; }
      const auto state = EncodedDocument::parse(*plan.state.data, compatibleConfigLimits());
      const auto* attributes = state ? state->document().find("attributes") : nullptr;
      const auto* networks = attributes ? attributes->find("networks") : nullptr;
      return networks && networks->type == Node::Type::List && networks->children.size() == 1
          && networks->children.front().type == Node::Type::Bytes && networks->children.front().bytes == "Public";
    }();
    if (hostRequested && !canHost && tagWarnings) {
      tagWarnings->push_back({ErrorCode::Unsupported, "Hosting requires an explicitly Public saved torrent"});
    }
    for (const auto action : tagEdit->tracker) {
      if (action == ArchiveTrackerAction::Host && !canHost) { continue; }
      try {
        plan.tracker = prepareTrackerImage(lease, hash, action, canHost, tracker);
      } catch (const Error& error) {
        if (tagWarnings) { tagWarnings->push_back(error); }
      }
      break;
    }
  }
  require(plan.tagMoves.empty() || !hasPendingFileOperation(lease), ErrorCode::Conflict,
      "Finish the current file operation before restoring archive tag moves");
  commit(lease, plan, stop, observer, {}, tagWarnings);
  if (lifecycleStart) { *lifecycleStart = start; }
  if (trackerChange) { *trackerChange = std::move(tracker); }
  if (notifications&&tagEdit) { *notifications=std::move(tagEdit->notifications); }
  return {};
} catch (const Error& error) {
  return std::unexpected(error);
} catch (const fileop::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::exception&) {
  return std::unexpected(Error{ErrorCode::Io, "Archive restoration did not finish"});
}

std::expected<void, Error> archiveStoppedDownload(const ProfileLease& lease, const core::TorrentHash& hash,
    std::int64_t archivedMillis, std::span<const std::string> manualTags, std::stop_token stop,
    DownloadArchiveRestoreObserver observer) try {
  auto access = take(lease.sourceAccess(true, stop));
  require(!hasPendingArchiveRestore(lease), ErrorCode::Conflict, "Recover the interrupted archive operation first");
  auto edits = take(detail::prepareDownloadArchiveExport(lease, hash, archivedMillis, manualTags, stop));
  require(!stop.stop_requested(), ErrorCode::Cancelled, "Archive operation cancelled");
  if (!edits.archiveDirectoryStamp) {
    edits.archiveDirectory = take(createStateDirectory(lease.directoryHandle(), "dlarchive"));
    edits.archiveDirectoryStamp = take(stateStamp(edits.archiveDirectory.get()));
  }
  const auto archiveStamp = *edits.archiveDirectoryStamp;
  const auto plan = makeExportPlan(lease, std::move(edits), archiveStamp);
  commit(lease, plan, stop, observer);
  return {};
} catch (const Error& error) {
  return std::unexpected(error);
} catch (const fileop::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::exception&) {
  return std::unexpected(Error{ErrorCode::Io, "Archiving the download did not finish"});
}

std::expected<void, Error> removeArchivedDownload(const ProfileLease& lease, const core::TorrentHash& hash,
    std::stop_token stop, DownloadArchiveRestoreObserver observer, bool deleteMetainfo,
    bool deletePayload, const ArchivePayloadRecycler& recycle, std::string_view confirmedRow) try {
  auto access = take(lease.sourceAccess(true, stop));
  require(!hasPendingArchiveRestore(lease), ErrorCode::Conflict, "Recover the interrupted archive operation first");
  auto edits = take(detail::prepareDownloadArchiveDiscard(lease, hash, stop));
  if (deletePayload && !confirmedRow.empty()) {
    require(archiveRowRevision(edits.source.configuration, edits.source.rowIndex) == confirmedRow,
        ErrorCode::Conflict, "The selected archive entry changed since it was displayed");
  }
  const auto plan = makeDiscardPlan(lease, std::move(edits), deleteMetainfo, deletePayload, recycle, stop);
  commit(lease, plan, stop, observer,recycle);
  return {};
} catch (const Error& error) {
  return std::unexpected(error);
} catch (const fileop::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::exception&) {
  return std::unexpected(Error{ErrorCode::Io, "Removing the archived download did not finish"});
}

std::expected<bool, Error> recoverArchiveRestore(const ProfileLease& lease,const ArchivePayloadRecycler& recycle) try {
  if (!hasPendingArchiveRestore(lease)) { return false; }
  auto access = take(lease.sourceAccess(true));
  take(requireNoPendingSubscriptionAcquisition(lease));
  require(!hasPendingTorrentIntake(lease) && !hasPendingCategoryDeletion(lease), ErrorCode::Conflict,
      "An unrelated profile recovery conflicts with archive restoration");
  const auto root = lease.directoryHandle();
  auto journal = capture(root, Journal);
  auto temporary = capture(root, JournalTemp);
  require(journal.bytes || temporary.bytes, ErrorCode::Conflict, "No complete archive restore journal is available");
  const auto encoded = journal.bytes.value_or(temporary.bytes.value_or(std::string{}));
  const auto profileId = stampId(take(stateStamp(root)));
  if (encoded.starts_with(TagMoveJournalPrefix) || encoded.starts_with(MetainfoTagMoveJournalPrefix) ||
      encoded.starts_with(FileActionJournalPrefix)||encoded.starts_with(FilePathJournalPrefix)||
      encoded.starts_with(MetainfoRenameJournalPrefix)) {
    require(journal.bytes.has_value(), ErrorCode::Conflict, "Archive tag move journal has no published predecessor");
    require(!take(stateStampAt(root, TrackerTemp)), ErrorCode::Conflict, "Unexpected tracker staging file during archive tag moves");
    require(!take(stateStampAt(root, CategoriesTemp)), ErrorCode::Conflict, "Unexpected category staging file during archive tag moves");
    auto moves = decodeTagMoveJournal(encoded);
    require(moves.profileId == profileId, ErrorCode::Conflict, "Archive tag moves belong to another profile");
    if (temporary.bytes) {
      if (*temporary.bytes != encoded) {
        require(moves.next<moves.steps.size()&&!hasPendingFileOperation(lease)&&!hasPendingOriginalCompaction(lease),
            ErrorCode::Conflict,
            "Unexpected archive tag move checkpoint");
        if (hasPendingMetainfoMove(root)) {
          const auto rename=pendingMetainfoRename(root,moves,moves.next);
          require(rename.has_value(),ErrorCode::Conflict,"An unrelated metainfo journal conflicts with the tag checkpoint");
          verifyMetainfoRename(lease,loadMetainfoMove(root,moves.hash,{},rename));
        }
        ++moves.next;
      }
      auto next = encodeTagMoveJournal(moves);
      require(next == *temporary.bytes, ErrorCode::Conflict, "Archive tag move checkpoint changed");
      temporary.releaseWitness();
      publish(root, Journal, JournalTemp, next, std::move(journal));
    }
    finishTagMoves(lease, std::move(moves), nullptr);
    return true;
  }
  const auto plan = decode(encoded);
  require(profileId == plan.profileId, ErrorCode::Conflict, "Archive restore journal belongs to another profile");
  if (journal.bytes && temporary.bytes && *temporary.bytes != encoded) {
    require(!plan.tagMoves.empty() && *temporary.bytes == encodeTagMoveJournal({plan.hash, plan.profileId, plan.tagMoves}),
        ErrorCode::Conflict, "Unexpected archive tag move continuation");
    temporary.releaseWitness();
    journal.releaseWitness();
  } else {
    temporary.releaseWitness();
    publish(root, Journal, JournalTemp, encoded, std::move(journal));
  }
  finish(lease, plan, encoded, nullptr,recycle);
  return true;
} catch (const Error& error) {
  return std::unexpected(error);
} catch (const fileop::Failure& failure) {
  return std::unexpected(failure.error);
} catch (const std::exception&) {
  return std::unexpected(Error{ErrorCode::Io, "Archive restoration recovery did not finish"});
}

} // namespace biglybtc::storage
