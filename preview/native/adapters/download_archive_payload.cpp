// SPDX-License-Identifier: GPL-2.0-or-later
#include "download_archive_payload.hpp"

#include "download_archive_restore.hpp"
#include "file_operation_io.hpp"
#include "original_filename_policy.hpp"
#include "original_storage_defaults.hpp"
#include "state_directory_listing.hpp"
#include "torrent_state.hpp"
#include "../platform/utf8_path.hpp"
#include "biglybtc/original_file_links.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <map>
#include <ranges>
#include <set>

namespace biglybtc::storage::detail {
namespace {
namespace fs=std::filesystem;
using Paths=std::vector<fs::path>;

void require(bool condition,ErrorCode code,const char* message){
  if(!condition){throw Error{code,message};}
}

template<class T>
T take(std::expected<T,Error> result){
  if(!result){throw std::move(result.error());}
  return std::move(*result);
}

bool beneath(const fs::path& root,const fs::path& target){
  auto current=target.begin();
  for(const auto& part:root){
    if(current==target.end()||!sameFilesystemComponent(part,*current)){return false;}
    ++current;
  }
  return true;
}

bool samePath(const fs::path& a,const fs::path& b){
  return beneath(a,b)&&beneath(b,a);
}

bool overlaps(const fs::path& a,const fs::path& b){
  return beneath(a,b)||beneath(b,a);
}

void checkStop(std::stop_token stop){
  require(!stop.stop_requested(),ErrorCode::Cancelled,"Archive data removal was cancelled");
}

fs::path saveRoot(const core::SavedDownload& saved,const compat::OriginalLayout& layout){
  const auto resolved=take(resolveOriginalSaveRoot(saved,layout));
  require(!resolved.saveDirectory.empty()&&resolved.saveFile.has_value(),ErrorCode::InvalidFormat,
      "The archived download has no resolved save location");
  auto root=platform::pathFromUtf8(resolved.saveDirectory)/platform::pathFromUtf8(*resolved.saveFile);
  fileop::pathShape(root);
  return root;
}

Paths selectedFiles(const core::Document& state,const compat::OriginalLayout& layout,const fs::path& root){
  const auto* attributes=state.find("attributes");
  std::vector<std::string> names;
  names.reserve(layout.files.size());
  for(const auto& file:layout.files){
    names.push_back(platform::pathToUtf8(layout.multifile?root/platform::pathFromUtf8(file.path):root));
  }
  const auto links=compat::resolveOriginalFileLinks(attributes?attributes->find("filelinks2"):nullptr,names);
  require(links&&links->diagnostics.empty(),ErrorCode::InvalidFormat,"The original file links are ambiguous");
  Paths paths;
  paths.reserve(names.size());
  for(std::size_t i=0;i<names.size();++i){
    auto path=platform::pathFromUtf8(links->byIndex[i]?links->byIndex[i]->target:names[i]);
    fileop::pathShape(path);
    paths.push_back(std::move(path));
  }
  return paths;
}

fs::path archiveNamedFile(const core::ArchivedFile& file,const fs::path& root){
  require(file.path.has_value(),ErrorCode::InvalidFormat,"An archived file has no saved path");
  const auto path=platform::pathFromUtf8(*file.path);
  if(file.relative){
    require(!path.is_absolute()&&!path.has_root_path(),ErrorCode::UnsafePath,"An archived relative file has a rooted path");
    auto resolved=root/path;
    fileop::pathShape(resolved);
    require(beneath(root,resolved)&&!samePath(root,resolved),ErrorCode::UnsafePath,"An archived relative file leaves its saved directory");
    return resolved;
  }
  fileop::pathShape(path);
  return path;
}

constexpr std::size_t MaximumDirectoryDepth = 32;

std::expected<Paths,Error> listPayloadDirectory(StateHandle directory,std::size_t maximum,std::stop_token stop={}) {
  auto names=listStateDirectoryNames(directory,maximum+2,stop);
  if (!names) { return names; }
  std::erase_if(*names,[](const auto& name){return name=="."||name=="..";});
  if (names->size()>maximum) {
    return std::unexpected(Error{ErrorCode::Unsupported,"Archive payload directory exceeds the cleanup limit"});
  }
  return names;
}

void collectDirectories(StateHandle directory,const fs::path& path,const StateStamp& own,
    std::optional<std::uint64_t> mount,std::size_t depth,std::size_t& remaining,
    const std::set<fs::path,FilesystemPathLess>& removing,std::vector<ArchivedPayloadEntry>& directories,
    std::stop_token stop) {
  checkStop(stop);
  if (depth > MaximumDirectoryDepth) { return; }
  fileop::pathShape(path);
  const auto names=take(listPayloadDirectory(directory,remaining,stop));
  remaining-=names.size();
  directories.push_back({path,own});
  for (const auto& name:names) {
    checkStop(stop);
    const auto info=stateStampAt(directory,name);
    if (!info||!*info||!(**info).directory) {
      // The original leaves the nested tree alone when a foreign file
      // remains in the top-level save folder.
      if (depth==0&&!removing.contains(path/name)) {
        directories.clear();
        return;
      }
      continue;
    }
    const auto& expected=**info;
    if (!expected.owned||expected.device!=own.device) { continue; }
    auto child=openDirectoryAt(directory,name);
    if (!child) { continue; }
    const auto held=take(stateStamp(child->get()));
    if (!sameStateDirectory(held,expected)) { continue; }
    if (mount) {
      const auto childMount=stateMountId(child->get());
      if (!childMount||*childMount!=*mount) { continue; }
    }
    collectDirectories(child->get(),path/name,held,mount,depth+1,remaining,removing,directories,stop);
  }
}

void collectPayloadDirectories(ArchivePayloadSelection& selection,std::stop_token stop) try {
  const auto parent=fileop::directory(selection.root.parent_path(),false,true);
  if (parent.get()==InvalidStateHandle) { return; }
  auto directory=openDirectoryAt(parent.get(),selection.root.filename());
  if (!directory) { return; }
  const auto held=take(stateStamp(directory->get()));
  const auto named=take(stateStampAt(parent.get(),selection.root.filename()));
  if (!named||!held.owned||!sameStateDirectory(*named,held)
      ||held.device!=take(stateStamp(parent.get())).device) { return; }
  const auto mount=stateMountId(directory->get());
  if (mount) {
    const auto parentMount=stateMountId(parent.get());
    if (!parentMount||*parentMount!=*mount) { return; }
  }
  std::set<fs::path,FilesystemPathLess> removing;
  for (const auto& file:selection.files) {
    if (samePath(file.path.parent_path(),selection.root)) { removing.insert(file.path); }
  }
  auto remaining=MaximumArchivePayloadDirectories-1;
  collectDirectories(directory->get(),selection.root,held,mount?std::optional{*mount}:std::nullopt,
      0,remaining,removing,selection.directories,stop);
} catch (const Error& error) {
  if (error.code==ErrorCode::Cancelled) { throw; }
  selection.directories.clear();
} catch (const fileop::Failure&) {
  selection.directories.clear();
}

void protectConfiguredDirectories(const ProfileLease& lease,ArchivePayloadSelection& selection) {
  if (selection.directories.empty()) { return; }
  const auto saving=stateStampAt(lease.directoryHandle(),"biglybt.config.saving");
  if (!saving||*saving) { selection.directories.clear();return; }
  const auto config=ConfigFile::load(lease,"biglybt.config");
  if (!config) {
    if (config.error().code!=ErrorCode::Missing) { selection.directories.clear(); }
    return;
  }
  if (config->recoverySource()!=RecoverySource::Primary) {
    selection.directories.clear();
    return;
  }
  for (const auto* key:{"Default save path","Completed Files Directory"}) {
    const auto* field=config->document().find(key);
    if (!field) { continue; }
    if (field->type!=core::Node::Type::Bytes) { selection.directories.clear();return; }
    if (field->bytes.empty()) { continue; }
    const auto path=platform::pathFromUtf8(field->bytes);
    std::error_code error;
    const auto canonical=fs::weakly_canonical(path,error);
    const auto normalized=path.lexically_normal();
    std::erase_if(selection.directories,[&](const auto& directory){
      return beneath(directory.path,normalized)||(!error&&beneath(directory.path,canonical));
    });
  }
}

bool rootContainsOnlyDirectories(const fs::path& root) {
  const auto directory=fileop::directory(root,false,true);
  if (directory.get()==InvalidStateHandle) { return false; }
  const auto names=listPayloadDirectory(directory.get(),MaximumArchivePayloadDirectories);
  if (!names) { return false; }
  return std::ranges::all_of(*names,[&](const auto& name){
    const auto info=stateStampAt(directory.get(),name);
    return info&&*info&&(**info).directory;
  });
}

void removeEmptyDirectory(const ArchivedPayloadEntry& entry) {
  const auto parent=fileop::directory(entry.path.parent_path(),false,true);
  if (parent.get()==InvalidStateHandle) { return; }
  if (retireEmptyDirectoryAt(parent.get(),entry.path.filename(),entry.stamp)) {
    static_cast<void>(syncStateDirectory(parent.get()));
  }
}

core::SavedDownload archivedInventoryRow(const DownloadArchiveRestoreSource& source){
  const auto doc=core::Document::parse("d9:downloadsl"+source.inventoryRow.originalBytes()+"ee",compatibleConfigLimits());
  require(doc.has_value(),ErrorCode::InvalidFormat,"Invalid archived download inventory snapshot");
  const auto saved=core::readLibrary(*doc);
  require(saved&&saved->issues.empty()&&saved->downloads.size()==1&&saved->downloads.front().hash==source.identity.originalKey,
      ErrorCode::Conflict,"The archived payload no longer has one saved owner");
  return saved->downloads.front();
}

} // namespace

std::expected<ArchivePayloadSelection,Error> selectArchivePayload(
    const ProfileLease& lease,const DownloadArchiveRestoreSource& source,std::stop_token stop) try {
  checkStop(stop);
  require(source.state.bytes.has_value(),ErrorCode::Missing,"The archived torrent metadata is missing");
  const auto state=core::Document::parse(*source.state.bytes,compatibleConfigLimits());
  require(state.has_value(),ErrorCode::InvalidFormat,"The archived torrent metadata is unreadable");
  const auto layout=take(readOriginalLayout(lease,*state));
  const auto root=saveRoot(archivedInventoryRow(source),layout);
  const auto profile=platform::pathFromUtf8(fileop::profilePath(lease));
  require(!overlaps(root,profile),ErrorCode::UnsafePath,"The archive payload root overlaps the saved profile");
  const auto entries=take(readDownloadArchive(lease,stop));
  require(entries.source&&entries.source->document().originalBytes()==source.configuration.document().originalBytes()
      &&source.rowIndex<entries.stubs.size(),ErrorCode::Conflict,"The archive changed during payload selection");
  const auto& selected=entries.stubs[source.rowIndex];
  require(selected.hash==source.identity.originalKey&&selected.metadata.savePath.has_value()
      &&samePath(root,platform::pathFromUtf8(*selected.metadata.savePath)),
      ErrorCode::Conflict,"The archive save location differs from the original download");

  ArchivePayloadSelection result{root,{}};
  if(!layout.multifile){
    // The original removes the simple torrent's save location, even when the
    // file list mentions a relocated link elsewhere.
    if(const auto stamp=fileop::inspect(root)){
      require(stamp->links==1&&stamp->owned,ErrorCode::UnsafePath,"The archived payload file is linked or belongs to another user");
      result.files.push_back({root,*stamp});
    }
    return result;
  }

  const auto paths=selectedFiles(*state,layout,root);
  const auto& archived=selected.metadata.fileEntries;
  require(archived.size()==paths.size(),ErrorCode::Conflict,"Archived file map differs from original torrent metadata");
  std::set<std::pair<std::uint64_t,std::uint64_t>> identities;
  for(std::size_t index=0;index<paths.size();++index){
    checkStop(stop);
    const auto path=archiveNamedFile(archived[index],root);
    const auto length=archived[index].length;
    require(length&&*length!=std::numeric_limits<std::int64_t>::min()&&std::abs(*length)==layout.files[index].bytes
        &&samePath(path,paths[index]),ErrorCode::Conflict,"An archived file differs from the original torrent layout");
    if(!beneath(root,path)||samePath(root,path)){continue;}
    if(const auto stamp=fileop::inspect(path)){
      require(stamp->links==1&&stamp->owned,ErrorCode::UnsafePath,"The archived payload file is linked or belongs to another user");
      require(identities.emplace(stamp->device,stamp->inode).second,ErrorCode::Conflict,
          "Multiple archived entries refer to the same existing payload file");
      result.files.push_back({path,*stamp});
    }
  }
  collectPayloadDirectories(result,stop);
  return result;
} catch(const Error& error){
  return std::unexpected(error);
} catch(const fileop::Failure& failure){
  return std::unexpected(failure.error);
} catch(const std::filesystem::filesystem_error&){
  return std::unexpected(Error{ErrorCode::UnsafePath,"Invalid archived payload path"});
} catch(const std::bad_alloc&){
  return std::unexpected(Error{ErrorCode::Io,"Cannot prepare archived payload paths"});
}

std::expected<void,Error> verifyArchivePayloadReferences(
    const ProfileLease& lease,const core::TorrentHash& removed,ArchivePayloadSelection& selection,std::stop_token stop) try {
  protectConfiguredDirectories(lease,selection);
  if(selection.files.empty()&&selection.directories.empty()){return {};}
  const auto protect=[&](const fs::path& path){
    require(std::ranges::none_of(selection.files,[&](const auto& file){return overlaps(file.path,path);}),
        ErrorCode::Conflict,"An archived payload file is still used by a different download");
    std::erase_if(selection.directories,[&](const auto& directory){return overlaps(directory.path,path);});
  };

  const auto current=take(readDownloadArchive(lease,stop));
  for(const auto& entry:current.stubs){
    checkStop(stop);
    if(entry.hash==removed){continue;}
    require(entry.hash&&entry.metadata.savePath&&entry.metadata.fileLengths.has_value(),ErrorCode::Conflict,
        "Another archived download has unresolved payload ownership");
    const auto root=platform::pathFromUtf8(*entry.metadata.savePath);
    fileop::pathShape(root);
    protect(root);
    for(const auto& file:entry.metadata.fileEntries){protect(archiveNamedFile(file,root));}
  }

  auto inventory=ConfigFile::load(lease,"downloads.config");
  if(!inventory&&inventory.error().code==ErrorCode::Missing){return {};}
  if(!inventory){return std::unexpected(inventory.error());}
  require(inventory->recoverySource()==RecoverySource::Primary,ErrorCode::Conflict,
      "Resolve library inventory recovery before removing archived payload");
  const auto library=core::readLibrary(inventory->document());
  require(library&&library->issues.empty(),ErrorCode::Conflict,"The saved library has unresolved payload ownership");
  if(library->downloads.empty()){return {};}
  const auto states=take(TorrentStateStore::open(lease));
  for(const auto& active:library->downloads){
    checkStop(stop);
    require(active.hash&&active.hash!=removed,ErrorCode::Conflict,
        "An archived payload has an active or unresolved download identity");
    const auto loaded=take(states.loadAttributes(lease,*active.hash));
    require(!loaded.recoveredBackup(),ErrorCode::Conflict,"An active download needs state recovery");
    const auto layout=take(readOriginalLayout(lease,loaded.document()));
    const auto root=saveRoot(active,layout);
    protect(root);
    for(const auto& file:selectedFiles(loaded.document(),layout,root)){protect(file);}
  }
  return {};
} catch(const Error& error){
  if (selection.files.empty()&&error.code!=ErrorCode::Cancelled) { selection.directories.clear();return {}; }
  return std::unexpected(error);
} catch(const fileop::Failure& failure){
  if (selection.files.empty()) { selection.directories.clear();return {}; }
  return std::unexpected(failure.error);
} catch(const std::filesystem::filesystem_error&){
  if (selection.files.empty()) { selection.directories.clear();return {}; }
  return std::unexpected(Error{ErrorCode::UnsafePath,"Invalid saved payload reference"});
} catch(const std::bad_alloc&){
  return std::unexpected(Error{ErrorCode::Io,"Cannot verify archived payload ownership"});
}

std::optional<StateStamp> inspectArchivePayloadDirectory(const fs::path& path) try {
  const auto directory=fileop::directory(path,false,true);
  if (directory.get()==InvalidStateHandle) { return {}; }
  const auto stamp=stateStamp(directory.get());
  if (!stamp||!stamp->owned||!stamp->directory) { return {}; }
  return *stamp;
} catch (const fileop::Failure&) {
  return {};
}

std::optional<StateStamp> wholeArchivePayloadDirectory(const ArchivePayloadSelection& selection) try {
  if (selection.files.empty()||selection.directories.empty()) { return {}; }
  using Entries=std::map<fs::path,const StateStamp*,FilesystemPathLess>;
  const auto index=[](const auto& entries) {
    Entries result;
    for (const auto& entry:entries) { result.emplace(entry.path,&entry.stamp); }
    return result;
  };
  const auto files=index(selection.files);
  const auto folders=index(selection.directories);
  const auto selectedRoot=folders.find(selection.root);
  if (selectedRoot==folders.end()) { return {}; }
  const auto parent=fileop::directory(selection.root.parent_path(),false,true);
  if (parent.get()==InvalidStateHandle) { return {}; }
  const auto mount=stateMountId(parent.get());

  std::size_t seenFiles=0,seenFolders=1; // The save root itself has no parent in the manifest.
  for (const auto& entry:selection.directories) {
    const auto directory=fileop::directory(entry.path,false,true);
    if (directory.get()==InvalidStateHandle||!sameStateDirectory(take(stateStamp(directory.get())),entry.stamp)) {
      return {};
    }
    if (mount) {
      const auto childMount=stateMountId(directory.get());
      if (!childMount||*childMount!=*mount) { return {}; }
    }
    const auto children=take(listPayloadDirectory(directory.get(),MaximumArchivePayloadDirectories));
    for (const auto& name:children) {
      const auto current=take(stateStampAt(directory.get(),name));
      if (!current||!current->owned||current->device!=entry.stamp.device) { return {}; }
      const auto path=entry.path/name;
      if (current->directory) {
        const auto planned=folders.find(path);
        if (planned==folders.end()||!sameStateDirectory(*current,*planned->second)) { return {}; }
        ++seenFolders;
      } else {
        const auto planned=files.find(path);
        if (!current->regular||planned==files.end()||!sameStateSnapshot(*current,*planned->second)) { return {}; }
        ++seenFiles;
      }
    }
  }
  if (seenFiles!=selection.files.size()||seenFolders!=selection.directories.size()) { return {}; }
  return *selectedRoot->second;
} catch (const Error&) {
  return {};
} catch (const fileop::Failure&) {
  return {};
}

void removeEmptyArchivePayloadDirectories(ArchivePayloadSelection& selection) try {
  if (selection.directories.empty()||!rootContainsOnlyDirectories(selection.root)) { return; }
  const FilesystemPathLess less;
  std::ranges::sort(selection.directories,[&](const auto& left,const auto& right){return less(right.path,left.path);});
  for (const auto& directory:selection.directories) {
    try { removeEmptyDirectory(directory); }
    catch (const fileop::Failure&) { }
  }
} catch (const fileop::Failure&) {
}

} // namespace biglybtc::storage::detail
