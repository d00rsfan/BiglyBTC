// SPDX-License-Identifier: GPL-2.0-or-later
#include "download_archive_dialog.hpp"
#include "library_window.hpp"
#include "download_archive.hpp"
#include "biglybtc/saved_categories.hpp"
#include "biglybtc/file_policy.hpp"
#include "biglybtc/file_selection_intent.hpp"
#include "encoded_document.hpp"
#include "file_operations.hpp"
#include "biglybtc/library.hpp"
#include "original_identity_digest.hpp"
#include "biglybtc/saved_download_tags.hpp"
#include "biglybtc/saved_services.hpp"
#include "tag_manager_startup.hpp"
#include "utf8_path.hpp"

#include <QApplication>
#include <QAction>
#include <QByteArray>
#include <QCheckBox>
#include <QDir>
#include <QItemSelectionModel>
#include <QMessageBox>
#include <QPushButton>
#include <QSystemTrayIcon>
#include <QTableView>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <array>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace biglybtc;

void require(bool ok, const char* message) {
  if (!ok) { throw std::runtime_error(message); }
}

std::string read(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  require(bool(file), "Read the archive fixture");
  return {std::istreambuf_iterator<char>(file), {}};
}

void write(const std::filesystem::path& path, std::string_view bytes) {
  std::ofstream file(path, std::ios::binary);
  file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  require(bool(file), "Write the isolated archive fixture");
}

std::string encode(std::string_view value) {
  return std::to_string(value.size()) + ':' + std::string(value);
}

storage::DownloadArchiveRestoreStage interruptAfter;

void interruptRestore(storage::DownloadArchiveRestoreStage stage) {
  if (stage == interruptAfter) { throw std::runtime_error("Interrupted archive transaction test"); }
}

void verifyDiscard(const std::filesystem::path& root, const core::TorrentHash& hash,
    std::optional<storage::DownloadArchiveRestoreStage> interrupt, bool deleteMetainfo,
    const std::optional<std::filesystem::path>& configuredDirectory) {
  const auto archive = root / "dlarchive";
  const auto state = archive / (hash.hex() + ".dat");
  const auto backup = archive / (hash.hex() + ".dat.bak");
  const auto inventory = read(root / "downloads.config");
  const auto tags = read(root / "tag.config");
  const auto torrents=configuredDirectory.value_or(root/"torrents");
  const auto config=root/"biglybt.config";
  std::string configuredSource;
  const auto metainfo=torrents/"original.torrent";
  const auto metainfoBackup=torrents/"original.torrent.bak";
  const auto savedTorrent=read(state);
  const auto catalogBefore=read(root/storage::DownloadArchiveFile);
  const auto snapshot=core::Document::parse(catalogBefore);
  require(snapshot&&snapshot->find("stubs")&&snapshot->find("stubs")->children.size()==1,"Read the selected archive row");
  const auto* owningRow=snapshot->find("stubs")->children.front().find("gm");
  require(owningRow,"Read the archive's original inventory entry");
  const auto referencingInventory="d9:downloadsl"+catalogBefore.substr(owningRow->begin,owningRow->end-owningRow->begin)+"ee";
  std::filesystem::create_directories(torrents);
  write(root / "original.torrent", "Keep original metadata");
  write(torrents/"neighbor.torrent","Keep neighboring metadata");
  write(archive / "foreign.dat", "Keep other archived state");
  write(backup,savedTorrent);
  write(metainfoBackup,savedTorrent);
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Hold the profile for archive removal");
    if (configuredDirectory) {
      write(metainfo,savedTorrent);
      const auto rejected=storage::removeArchivedDownload(*lease,hash,{},nullptr,true);
      require(!rejected&&rejected.error().code==storage::ErrorCode::Unsupported
          &&!storage::hasPendingArchiveRestore(*lease)&&read(metainfo)==savedTorrent,
          "Refuse metainfo in an external directory until the saved setting names it");
      auto values=core::Document::parse(std::filesystem::exists(config)?read(config):"de");
      require(values&&values->replaceValue("General_sDefaultTorrent_Directory",encode(platform::pathToUtf8(torrents))),
          "Set the original metainfo directory in the generated profile");
      configuredSource=values->serialize();
      write(config,configuredSource);
    }
    if (deleteMetainfo) {
      write(metainfo,"Unrelated replacement contents");
      const auto rejected=storage::removeArchivedDownload(*lease,hash,{},nullptr,true);
      require(!rejected&&!storage::hasPendingArchiveRestore(*lease)&&read(root/storage::DownloadArchiveFile)==catalogBefore
          &&read(metainfo)=="Unrelated replacement contents","Reject replaced .torrent files before archive publication");
    }
    write(metainfo,savedTorrent);
    if (deleteMetainfo) {
      write(root/"downloads.config",referencingInventory);
      const auto conflict=storage::removeArchivedDownload(*lease,hash,{},nullptr,true);
      require(!conflict&&conflict.error().code==storage::ErrorCode::Conflict&&!storage::hasPendingArchiveRestore(*lease)
          &&read(metainfo)==savedTorrent&&read(root/storage::DownloadArchiveFile)==catalogBefore,
          "Keep metainfo referenced by the active library");
      write(root/"downloads.config",inventory);
    }
    if (interrupt) { interruptAfter = *interrupt; }
    const auto result = storage::removeArchivedDownload(*lease, hash, {}, interrupt ? interruptRestore : nullptr,deleteMetainfo);
    require(result.has_value() != interrupt.has_value(), result ? "Interruption was not observed" : result.error().message.c_str());
    require(storage::hasPendingArchiveRestore(*lease) == interrupt.has_value(), "Detect a pending archive removal");
  }
  if (interrupt) {
    if (*interrupt == storage::DownloadArchiveRestoreStage::CatalogPublished) {
      if (deleteMetainfo) { require(std::filesystem::remove(metainfo), "Simulate the first owned metainfo removal before exit"); }
      require(std::filesystem::remove(state), "Simulate the first owned state removal before a process exit");
    }
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Reopen an interrupted archive removal");
    if (deleteMetainfo) {
      write(root/"downloads.config",referencingInventory);
      const auto conflict=storage::recoverArchiveRestore(*lease);
      require(!conflict&&conflict.error().code==storage::ErrorCode::Conflict&&storage::hasPendingArchiveRestore(*lease)
          &&read(metainfoBackup)==savedTorrent,"Preserve a newly referenced backup during interrupted removal");
      write(root/"downloads.config",inventory);
    }
    if (configuredDirectory) {
      auto values=core::Document::parse(configuredSource);
      require(values&&values->replaceValue("General_sDefaultTorrent_Directory",encode(platform::pathToUtf8(archive))),
          "Change the saved metainfo directory during recovery");
      write(config,values->serialize());
      const auto conflict=storage::recoverArchiveRestore(*lease);
      require(!conflict&&conflict.error().code==storage::ErrorCode::Conflict&&storage::hasPendingArchiveRestore(*lease)
          &&read(metainfoBackup)==savedTorrent,"Preserve the pending backup when the saved directory changes");
      write(config,configuredSource);
    }
    const auto recovered = storage::recoverArchiveRestore(*lease);
    require(recovered && *recovered, recovered ? "No archive removal was recovered" : recovered.error().message.c_str());
  }
  auto lease = storage::ProfileLease::acquire(root);
  require(lease.has_value() && !storage::hasPendingArchiveRestore(*lease), "Retire the archive removal journal");
  require(read(root / storage::DownloadArchiveFile) == "d4:note4:kept5:stubslee", "Remove only the selected archive row");
  require(!std::filesystem::exists(state) && !std::filesystem::exists(backup) && !std::filesystem::exists(archive / hash.hex()),
      "Retire the selected archived state, backup and auxiliary tree");
  require(deleteMetainfo?(!std::filesystem::exists(metainfo)&&!std::filesystem::exists(metainfoBackup)):
      (read(metainfo)==savedTorrent&&read(metainfoBackup)==savedTorrent),"Respect the explicit metainfo removal option");
  require(read(root / "downloads.config") == inventory && read(root / "tag.config") == tags
      && read(root / "fixture.bin") == "payload" && read(root / "original.torrent") == "Keep original metadata"
      && read(archive / "foreign.dat") == "Keep other archived state"&&read(torrents/"neighbor.torrent")=="Keep neighboring metadata",
      "Keep payload, unrelated torrent metadata and unrelated profile files");
}

enum class ArchiveFolderCase {
  ForeignAtRoot, Empty, Protected, Replaced, LateForeign, AllFilesMissing,
  Group, GroupRefused, GroupAfterMove, ForeignNested, LateNested,
  IgnoreDefault, IgnoreCustomTop, IgnoreChanged, IgnoreReplaced, IgnoreTurkish
};

void verifyDataDiscard(bool recycle,bool interrupt,ArchiveFolderCase folders=ArchiveFolderCase::ForeignAtRoot) {
  namespace fs=std::filesystem;
  QTemporaryDir work;
  require(work.isValid(),"Create an isolated archive payload profile");
  const auto base=fs::canonical(fs::path(work.path().toStdU16String()));
  const auto profile=base/"profile",payload=base/"bundle",outside=base/"linked.bin";
  fs::create_directories(profile/"dlarchive");
  fs::create_directories(profile/"active");
  fs::create_directories(payload/"empty"/"child");
  fs::create_directories(payload/"part");
  write(payload/"one","1234");
  write(payload/"part"/"two","56789");
  if (folders==ArchiveFolderCase::ForeignAtRoot) { write(payload/"unowned","unrelated"); }
  const bool customIgnore=folders==ArchiveFolderCase::IgnoreCustomTop||folders==ArchiveFolderCase::IgnoreChanged
      ||folders==ArchiveFolderCase::IgnoreReplaced;
  if (folders==ArchiveFolderCase::IgnoreDefault) {
    write(payload/".DS_Store","finder");
    write(payload/"empty"/"child"/"ThUmBs.Db","thumbnail");
  }
  if (folders==ArchiveFolderCase::IgnoreTurkish) {
    write(payload/"DESKTOP.INI","foreign in Turkish");
    write(payload/"Thumbs.DB","matching default ignore");
  }
  if (customIgnore) {
    write(payload/"Scrap.TMP","original ignored");
    write(payload/"empty"/"child"/"Scrap.TMP","nested ignored");
  }
  if (folders==ArchiveFolderCase::IgnoreCustomTop) { write(payload/"unowned","unrelated"); }
  if (folders==ArchiveFolderCase::Protected) { fs::create_directory(payload/"complete"); }
  if (folders==ArchiveFolderCase::Protected||folders==ArchiveFolderCase::ForeignNested) {
    fs::create_directories(payload/"keep");
    write(payload/"keep"/"unowned","unrelated");
  }
  write(outside,"linked");
  write(profile/"downloads.config","d9:downloadslee");
  const auto setting=std::string("d")+encode("Move Deleted Data To Recycle Bin")+(recycle?"i1e":"i0e");
  const auto ignoredSetting=encode("File.Torrent.IgnoreFiles");
  const auto localeSetting=folders==ArchiveFolderCase::IgnoreTurkish?encode("locale")+encode("tr_TR"):std::string{};
  write(profile/"biglybt.config",setting+localeSetting
      +(customIgnore?ignoredSetting+encode("  scrap.tmp ; ;  other.BAK "):std::string{})+"e");
  const auto leaf=[](std::string_view name,int size,std::string_view parent={}){
    return "d6:lengthi"+std::to_string(size)+"e4:pathl"
        +(parent.empty()?std::string{}:encode(parent))+encode(name)+"ee";
  };
  const auto link="2\n"+platform::pathToUtf8(payload/"linked")+"\n"+platform::pathToUtf8(outside);
  const auto state="d10:attributesd10:filelinks2l"+encode(link)+"ee4:infod5:filesl"
      +leaf("one",4)+leaf("two",5,"part")+leaf("linked",6)+"e4:name6:bundle12:piece lengthi16384e6:pieces"+encode(std::string(20,'p'))+"ee";
  const auto torrent=core::Document::parse(state);
  require(bool(torrent),"Build an original multi-file archive state");
  const auto identity=storage::digestOriginalTorrentIdentity(*torrent);
  require(bool(identity),"Read the original multi-file identity");
  const auto id=identity->originalKey.bytes();
  const std::string raw(reinterpret_cast<const char*>(id.data()),id.size());
  const auto statePath=profile/"dlarchive"/(identity->originalKey.hex()+".dat");
  write(statePath,state);
  const auto inventory="d8:save_dir"+encode(platform::pathToUtf8(base))+"9:save_file6:bundle5:statei70e7:torrent"
      +encode(platform::pathToUtf8(statePath))+"12:torrent_hash"+encode(raw)+"e";
  const auto row="d5:filesld3:leni4e3:rel3:oneed3:leni5e3:rel"+encode(platform::pathToUtf8(fs::path("part")/"two"))
      +"ed4:file"+encode(platform::pathToUtf8(outside))
      +"3:leni6eee2:gm"+inventory+"4:hash"+encode(raw)+"1:l"+encode(platform::pathToUtf8(payload))+"e";
  const auto archive="d5:stubsl"+row+"ee";
  write(profile/storage::DownloadArchiveFile,archive);

  unsigned recycled=0,groupAttempts=0;
  const bool movedBeforeRecovery=folders==ArchiveFolderCase::GroupAfterMove;
  const bool interruptBeforeDeletion=interrupt&&(!recycle||movedBeforeRecovery||folders==ArchiveFolderCase::LateNested);
  bool failSecond=recycle&&interrupt&&!interruptBeforeDeletion;
  const storage::ArchivePayloadRecycler recycler=[&](const fs::path& file)->std::expected<void,storage::Error>{
    if (file==payload) {
      ++groupAttempts;
      if (folders==ArchiveFolderCase::GroupRefused||failSecond) {
        return std::unexpected(storage::Error{storage::ErrorCode::Io,"Injected directory trash refusal"});
      }
    }
    if(failSecond&&file.filename()=="two"){
      failSecond=false;
      return std::unexpected(storage::Error{storage::ErrorCode::Io,"Injected system trash refusal"});
    }
    fs::rename(file,base/("trash-"+file.filename().string()));
    ++recycled;
    return {};
  };
  {
    auto lease=storage::ProfileLease::acquire(profile);
    require(bool(lease),"Own the generated archive data profile");
    const auto observed = storage::readDownloadArchive(*lease);
    require(bool(observed) && observed->source.has_value(), "Read the displayed archive entry");
    const auto revision = storage::archiveRowRevision(*observed->source, 0);
    require(!revision.empty(), "Identify the displayed archive entry");
    const auto updatedRow = row.substr(0, row.size() - 1) + "4:name7:changede";
    write(profile/storage::DownloadArchiveFile, "d5:stubsl" + updatedRow + "ee");
    const auto stale = storage::removeArchivedDownload(*lease, identity->originalKey, {}, nullptr, false, true, recycler, revision);
    require(!stale && stale.error().code == storage::ErrorCode::Conflict && !storage::hasPendingArchiveRestore(*lease)
        && read(payload/"one") == "1234", "Refuse to remove data from an archive entry that changed after confirmation");
    write(profile/storage::DownloadArchiveFile, "d5:stubsl" + row + "d4:hash20:abcdefghijklmnopqrst1:l"
        + encode(platform::pathToUtf8(payload/"one")) + "eee");
    const auto inUse=storage::removeArchivedDownload(*lease,identity->originalKey,{},nullptr,false,true,recycler);
    require(!inUse&&inUse.error().code==storage::ErrorCode::Conflict&&!storage::hasPendingArchiveRestore(*lease)
        &&read(payload/"one")=="1234","Protect a payload also used by a different archived entry");
    write(profile/storage::DownloadArchiveFile,archive);
    if (folders==ArchiveFolderCase::AllFilesMissing) {
      require(fs::remove(payload/"one")&&fs::remove(payload/"part"/"two"),"Remove the generated payload before confirming");
    }
    if(interruptBeforeDeletion){interruptAfter=storage::DownloadArchiveRestoreStage::CatalogPublished;}
    const auto result=storage::removeArchivedDownload(*lease,identity->originalKey,{},
        interruptBeforeDeletion?interruptRestore:nullptr,false,true,recycler,revision);
    require(bool(result)!=interrupt,result?"Expected an interrupted operation":result.error().message.c_str());
    require(storage::hasPendingArchiveRestore(*lease)==interrupt,"Keep the journal across partial archive data removal");
  }
  if(interrupt){
    const auto journal=read(profile/"BiglyBTC.archive-restore");
    const auto version=customIgnore?"7:versioni9ee":
        folders==ArchiveFolderCase::ForeignAtRoot?"7:versioni7ee":"7:versioni8ee";
    require(journal.ends_with(version),"Keep legacy file-only journals readable and version directory intents");
    if(!recycle){require(fs::remove(payload/"one"),"Simulate one completed removal before an interrupted process");}
    if (movedBeforeRecovery) { fs::rename(payload,base/"trash-bundle"); }
    if (folders==ArchiveFolderCase::Replaced) {
      fs::rename(payload/"empty",base/"retired-directory");
      fs::create_directory(payload/"empty");
    }
    if (folders==ArchiveFolderCase::LateForeign) { write(payload/"unowned","unrelated"); }
    if (folders==ArchiveFolderCase::LateNested) { write(payload/"empty"/"child"/"unowned","unrelated"); }
    if (folders==ArchiveFolderCase::IgnoreChanged) {
      write(profile/"biglybt.config",setting+ignoredSetting+encode("")+"e");
    }
    if (folders==ArchiveFolderCase::IgnoreReplaced) {
      fs::rename(payload/"Scrap.TMP",base/"retired-ignored");
      write(payload/"Scrap.TMP","new ignored");
    }
    if (folders==ArchiveFolderCase::Protected) {
      write(profile/"biglybt.config",setting+encode("Default save path")+encode(platform::pathToUtf8(payload/"empty"))
          +encode("Completed Files Directory")+encode(platform::pathToUtf8(payload/"complete"))+"e");
    }
    auto lease=storage::ProfileLease::acquire(profile);
    require(bool(lease),"Reopen the generated profile before recovering payload removal");
    const auto result=storage::recoverArchiveRestore(*lease,recycler);
    require(result&&*result,result?"Missing recovered removal":result.error().message.c_str());
    require(!storage::hasPendingArchiveRestore(*lease),"Retire the payload journal after recovery");
  }
  require(!fs::exists(payload/"one")&&!fs::exists(payload/"part"/"two")&&!fs::exists(statePath),
      "Retire the selected in-root archive payload and archived state");
  require(read(outside)=="linked","Preserve external links");
  switch (folders) {
    case ArchiveFolderCase::ForeignAtRoot:
    case ArchiveFolderCase::LateForeign:
      require(read(payload/"unowned")=="unrelated"&&fs::is_directory(payload/"part")&&fs::is_directory(payload/"empty"/"child"),
          "Preserve unrelated root content and its directory tree");
      break;
    case ArchiveFolderCase::Empty:
    case ArchiveFolderCase::AllFilesMissing:
    case ArchiveFolderCase::Group:
    case ArchiveFolderCase::GroupRefused:
    case ArchiveFolderCase::GroupAfterMove:
    case ArchiveFolderCase::IgnoreDefault:
      require(!fs::exists(payload),"Retire the empty multi-file tree without touching its enclosing save folder");
      break;
    case ArchiveFolderCase::IgnoreCustomTop:
      require(!fs::exists(payload/"Scrap.TMP")&&read(payload/"unowned")=="unrelated"
          &&read(payload/"empty"/"child"/"Scrap.TMP")=="nested ignored",
          "Remove a configured ignored root file and keep nested data under a root with foreign files");
      break;
    case ArchiveFolderCase::IgnoreTurkish:
      require(read(payload/"DESKTOP.INI")=="foreign in Turkish"&&!fs::exists(payload/"Thumbs.DB"),
          "Preserve the dotless-I filename under the original Turkish case rule");
      break;
    case ArchiveFolderCase::IgnoreChanged:
      require(read(payload/"Scrap.TMP")=="original ignored"
          &&read(payload/"empty"/"child"/"Scrap.TMP")=="nested ignored",
          "An ignore setting withdrawn before recovery preserves both files");
      break;
    case ArchiveFolderCase::IgnoreReplaced:
      require(read(payload/"Scrap.TMP")=="new ignored"&&read(base/"retired-ignored")=="original ignored"
          &&read(payload/"empty"/"child"/"Scrap.TMP")=="nested ignored",
          "Preserve a replacement ignored file and its foreign root");
      break;
    case ArchiveFolderCase::LateNested:
      require(read(payload/"empty"/"child"/"unowned")=="unrelated"&&!fs::exists(payload/"part"),
          "Recheck nested files introduced after the removal was recorded");
      break;
    case ArchiveFolderCase::ForeignNested:
      require(read(payload/"keep"/"unowned")=="unrelated"&&!fs::exists(payload/"part"),
          "Use file-by-file recycling when an unrelated nested file remains");
      break;
    case ArchiveFolderCase::Protected:
      require(read(payload/"keep"/"unowned")=="unrelated"&&fs::is_directory(payload/"empty")
          &&!fs::exists(payload/"empty"/"child")&&fs::is_directory(payload/"complete")&&!fs::exists(payload/"part"),
          "Honor the current default save and completed paths while retiring other empty subfolders");
      break;
    case ArchiveFolderCase::Replaced:
      require(fs::is_directory(payload/"empty")&&fs::is_directory(base/"retired-directory"/"child")
          &&!fs::exists(payload/"part"),"Leave replacement directories and remove the remaining original empty tree");
      break;
  }
  require(read(profile/storage::DownloadArchiveFile)=="d5:stubslee","Remove the chosen archived entry");
  if (folders==ArchiveFolderCase::Group||movedBeforeRecovery) {
    const unsigned calls=movedBeforeRecovery?0:1;
    require(recycled==calls&&groupAttempts==calls&&read(base/"trash-bundle"/"one")=="1234"
        &&read(base/"trash-bundle"/"part"/"two")=="56789"&&fs::is_directory(base/"trash-bundle"/"empty"/"child"),
        "Move the exact archive folder once, preserving the original directory structure");
  } else if (recycle) {
    const unsigned expectedGroup=(folders==ArchiveFolderCase::GroupRefused||folders==ArchiveFolderCase::Empty)?1:0;
    require(recycled==2&&groupAttempts==expectedGroup&&read(base/"trash-one")=="1234"&&read(base/"trash-two")=="56789",
        "Recycle the exact files once when no complete owned group can be moved");
  } else {
    require(recycled==0&&groupAttempts==0,"Apply the saved permanent-delete preference");
  }
}

enum class MovedMetainfo { None, Valid, Foreign, OriginalStillPresent };
enum class ArchiveLifecycle { None, ForceLast, ClearLast, Queue };
enum class ArchiveMembership { None, Assign, Pause, Resume, Stop, Queue };

enum class ArchiveScriptTest {
  Enabled, Disabled, FailedCommand, MissingProvider, DisabledPlugin, Recovery, ClearNetworks, InvalidNetwork,
  InvalidAttribute
};

void verifyArchiveScriptActions(ArchiveScriptTest test) {
  QTemporaryDir area;
  require(area.isValid(), "Create the isolated archive script profile");
  const auto root = std::filesystem::path(area.path().toStdU16String());
  std::filesystem::create_directory(root / "active");
  std::filesystem::create_directory(root / "dlarchive");
  const auto torrent = "d10:attributesd8:networksl6:Publicee4:infod6:lengthi7e4:name11:fixture.bin"
      "12:piece lengthi16384e6:pieces20:"
      + std::string(20, 'p') + "ee";
  const auto hash = storage::digestOriginalTorrentIdentity(*core::Document::parse(torrent)).value().originalKey;
  const auto key = hash.bytes();
  const auto identifier = encode({reinterpret_cast<const char*>(key.data()), key.size()});
  const auto source = root / "dlarchive" / (hash.hex() + ".dat");
  write(source, torrent);
  write(root / "downloads.config", "d9:downloadslee");
  if (test == ArchiveScriptTest::DisabledPlugin) {
    write(root / "biglybt.config", "d" + encode("PluginInfo.azintsimpleapi.enabled") + "i0ee");
  }
  const auto row = "d8:save_dir" + encode(platform::pathToUtf8(root)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
      + encode(platform::pathToUtf8(root / "fixture.torrent")) + "12:torrent_hash" + identifier + 'e';
  write(root / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + identifier + "1:tl6:Victim6:Scripteeee");
  const auto tail = test == ArchiveScriptTest::FailedCommand
      ? "method=removetag&tag=Missing;method=addtag&tag=Too+late" : "method=removetag&tag=Victim";
  const auto network = test == ArchiveScriptTest::InvalidNetwork
      ? "method=setnetworks&networks=I2P%2Cwrong;"
      : "method=setnetworks&networks=I2P%2C+public%2CTOR%2C%2C;";
  const auto scriptAttributes = test == ArchiveScriptTest::InvalidAttribute
      ? "method=setdownloadattribute&name=displayName&value=Archive+label&name=completedOn&value=%2B-1;"
      : "method=setdownloadattribute&name=displayName&value=Archive+label&name=userComment&value=Note+%23+1"
        "&name=completedOn&value=%2B1790000123&name=uploadSpeedLimit&value=-1"
        "&name=downloadSpeedLimit&value=250000;";
  const auto clear = test == ArchiveScriptTest::ClearNetworks ? ";method=setnetworks&networks=" : "";
  const std::string script = test == ArchiveScriptTest::MissingProvider ? R"(javascript("true"))"
      : std::string(R"(PlUgIn("simpleapi+,)") + network + scriptAttributes
          + "method=ADDTAG&tag=Cascade&hash=ignore;method=removetag&tag=Cascade+done;"
          + "method=addtag&tag=From+script%20%26%20x%3By%3Dz;" + tail + clear + R"("))";
  const auto settings = "d7:eos.scr" + encode(script) + "5:pp.32i"
      + (test == ArchiveScriptTest::Disabled ? "0ee" : "1ee");
  write(root / "tag.config", "d1:3d1:1d1:c" + settings + "1:n6:Script1:olee1:2d1:n6:Victim1:olee"
      "1:3d1:cd6:eos.atl" + encode(std::to_string((3LL << 32) | 4))
      + "e7:pp.2048i1ee1:n7:Cascade1:olee1:4d1:n12:Cascade done1:oleeee");
  const bool recovery = test == ArchiveScriptTest::Recovery;
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Open the isolated archive script profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Capture archive script settings");
    std::vector<storage::Error> warnings;
    interruptAfter = storage::DownloadArchiveRestoreStage::TagsPublished;
    const auto restored = storage::restoreArchivedDownload(*lease, hash, {}, recovery ? interruptRestore : nullptr,
        &*mode, false, nullptr, &warnings);
    if (!restored && !recovery) { throw std::runtime_error(restored.error().message); }
    require(restored.has_value() != recovery && storage::hasPendingArchiveRestore(*lease) == recovery,
        "Archive script effects follow the restore transaction");
    const auto failed = test == ArchiveScriptTest::FailedCommand || test == ArchiveScriptTest::MissingProvider
        || test == ArchiveScriptTest::DisabledPlugin || test == ArchiveScriptTest::InvalidNetwork
        || test == ArchiveScriptTest::InvalidAttribute;
    require(warnings.size() == (failed ? 1 : 0)
        && (!failed || warnings.front().message.starts_with("Script on tag Script failed.")),
        "Report the affected tag once for a failed script");
  }
  const auto finalTags = read(root / "tag.config");
  if (recovery) {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value() && storage::recoverArchiveRestore(*lease) == true
        && read(root / "tag.config") == finalTags, "Recovery publishes the exact script effects without replaying the script");
  }
  const auto tags = core::readSavedDownloadTags(finalTags);
  require(tags && tags->issues.empty(), "Read the tag configuration after script replay");
  const auto find = [&](std::string_view name) {
    return std::ranges::find_if(tags->tags, [&](const auto& tag) { return tag.rawName == name; });
  };
  const auto member = [&](std::string_view name) {
    const auto found = find(name);
    return found != tags->tags.end() && found->uniqueHashes == std::vector{hash};
  };
  const bool completed = test == ArchiveScriptTest::Enabled || recovery || test == ArchiveScriptTest::ClearNetworks;
  const bool ran = completed || test == ArchiveScriptTest::FailedCommand;
  const bool changedFirstAttribute = ran || test == ArchiveScriptTest::InvalidAttribute;
  require(member("Script") && member("Cascade") == ran && member("Cascade done") == ran
      && member("From script & x;y=z") == ran, "Apply script membership and its FIFO cascade");
  require(member("Victim") != completed
      && find("Too late") == tags->tags.end(), "Stop the current script at its first failing command");
  const auto state = core::Document::parse(read(root / "active" / (hash.hex() + ".dat")));
  const auto* attributes = state ? state->find("attributes") : nullptr;
  const auto* networks = attributes ? attributes->find("networks") : nullptr;
  require(networks && networks->type == core::Node::Type::List, "Read the restored network list");
  const auto encodedNetworks = core::encodeValue(*networks);
  const auto expectedNetworks = test == ArchiveScriptTest::ClearNetworks ? "le" :
      changedFirstAttribute ? "l3:I2P6:Public3:Tore" : "l6:Publice";
  require(encodedNetworks && *encodedNetworks == expectedNetworks,
      "Retain valid script network changes and leave the network list intact on invalid input");
  const auto* display = attributes ? attributes->find("displayname") : nullptr;
  require(changedFirstAttribute ? display && display->bytes == "Archive label" : !display,
      "Retain display names applied before a script error");
  const auto* comment = attributes ? attributes->find("comment") : nullptr;
  const auto* completion = attributes ? attributes->find("complt") : nullptr;
  if (ran) {
    constexpr std::int64_t CompletedMillis = 1790000123000;
    const auto* parameters = attributes->find("parameters");
    const auto* parameter = parameters ? parameters->find("stats.download.completed.time") : nullptr;
    require(comment && comment->bytes == "Note # 1" && completion && completion->integer == CompletedMillis
        && parameter && parameter->integer == CompletedMillis, "Save the user comment and both completion fields");
    const auto inventory = core::Document::parse(read(root / "downloads.config"));
    const auto* downloads = inventory ? inventory->find("downloads") : nullptr;
    require(downloads && downloads->children.size() == 1, "Read the restored inventory after attribute edits");
    const auto& restored = downloads->children.front();
    const auto* upload = restored.find("maxul");
    const auto* download = restored.find("maxdl");
    require(upload && upload->integer == -1 && download && download->integer == 250000,
        "Save the script rate limits in the restored inventory");
  } else {
    require(!comment && !completion, "Keep subsequent attributes untouched after a failed script command");
  }
  require(finalTags.contains(encode(script)) && !std::filesystem::exists(source),
      "Retain the script definition and retire the restored archive");
}

void verifyArchiveScriptTrackerOptions() {
  struct Scenario {
    std::string_view arguments;
    int expected;
    bool warning = false;
    bool disabledPlugin = false;
    bool malformedOptions = false;
    std::string_view plugin="azbpdhdtracker";
  };
  constexpr Scenario scenarios[] = {
    {"id%3DDHT%26enableannounce%3DN", 0},
    {"id%3DAZBPDHDTRACKER%26enableannounce%3Dy", 1},
    {"id%3DDHT%26enableannounce%3Dmaybe", 2, true},
    {"id%3DDHT", 2, true},
    {"id%3Dunknown%26enableannounce%3D0", 2, true},
    {"id%3DDHT%26enableannounce%3D0", 2, true, true},
    {"id%3DDHT%26enableannounce%3D0", 2, true, false, true},
    {"id%3DI2P%26enableannounce%3Dfalse", 0, false, false, false, "azneti2phelper"},
    {"id%3DAZNETI2PHELPER%26enableannounce%3D1", 1, false, false, false, "azneti2phelper"},
    {"id%3DI2P%26enableannounce%3D0", 2, true, true, false, "azneti2phelper"},
    {"id%3Dmldht%26enableannounce%3D0", 0, false, false, false, "mldht"},
    {"id%3Dmldht%26enableannounce%3Dtrue", 1, false, false, false, "mldht"},
    {"id%3Dmldht%26enableannounce%3D0", 2, true, true, false, "mldht"},
  };
  for (const auto& scenario : scenarios) {
    QTemporaryDir area;
    require(area.isValid(), "Create the isolated archive tracker plugin profile");
    const std::filesystem::path root(area.path().toStdU16String());
    std::filesystem::create_directory(root / "active");
    std::filesystem::create_directory(root / "dlarchive");
    const auto tracker = scenario.malformedOptions ? "7:invalid" : "d14:enableannouncei2e6:opaque4:keepe";
    const auto independent = scenario.plugin=="mldht"?"azbpdhdtracker":"mldht";
    const auto torrent = "d10:attributesd11:peersourcesl7:Tracker3:DHte13:pluginoptionsd"
        + encode(scenario.plugin) + tracker + encode(independent) + "d14:enableannouncei0eeee4:infod6:lengthi7e4:name11:fixture.bin"
        "12:piece lengthi16384e6:pieces20:" + std::string(20, 'p') + "ee";
    const auto state = core::Document::parse(torrent);
    require(state.has_value(), "Build the archived tracker plugin state");
    const auto hash = storage::digestOriginalTorrentIdentity(*state).value().originalKey;
    const auto bytes = hash.bytes();
    const auto key = encode({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    write(root / "dlarchive" / (hash.hex() + ".dat"), torrent);
    write(root / "downloads.config", "d9:downloadslee");
    if (scenario.disabledPlugin) {
      write(root / "biglybt.config", "d" + encode("PluginInfo."+std::string(scenario.plugin)+".enabled") + "i0ee");
    }
    const auto row = "d8:save_dir" + encode(platform::pathToUtf8(root)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
        + encode(platform::pathToUtf8(root / "fixture.torrent")) + "12:torrent_hash" + key + 'e';
    write(root / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + key + "1:tl6:Scripteeee");
    const auto script = std::string(R"(plugin("simpleapi,method=setdownloadattribute&name=displayname&value=Kept&name=pluginoption&value=)")
        + std::string(scenario.arguments) + R"(&name=usercomment&value=Finished"))";
    write(root / "tag.config", "d1:3d1:1d1:cd7:eos.scr" + encode(script) + "5:pp.32i1ee1:n6:Script1:oleeee");

    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Open the isolated archive tracker plugin profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Capture archived tracker plugin script settings");
    std::vector<storage::Error> warnings;
    const auto restored = storage::restoreArchivedDownload(*lease, hash, {}, nullptr, &*mode, false, nullptr, &warnings);
    if (!restored) { throw std::runtime_error(restored.error().message); }
    require(warnings.size() == (scenario.warning ? 1u : 0u), "Report an invalid or unavailable tracker plugin option");
    const auto active = core::Document::parse(read(root / "active" / (hash.hex() + ".dat")));
    const auto* attributes = active ? active->find("attributes") : nullptr;
    const auto* options = attributes ? attributes->find("pluginoptions") : nullptr;
    const auto* dht = options ? options->find(scenario.plugin) : nullptr;
    const auto* unrelated = options ? options->find(independent) : nullptr;
    const auto* enabled = dht ? dht->find("enableannounce") : nullptr;
    const auto* opaque = dht ? dht->find("opaque") : nullptr;
    require(scenario.malformedOptions ? dht && dht->bytes == "invalid" :
        enabled && enabled->integer == scenario.expected && opaque && opaque->bytes == "keep",
        "Update only the option for the selected tracker plugin");
    const auto* sources = attributes ? attributes->find("peersources") : nullptr;
    const auto* display = attributes ? attributes->find("displayname") : nullptr;
    const auto* comment = attributes ? attributes->find("comment") : nullptr;
    require(unrelated && core::encodeValue(*unrelated) == "d14:enableannouncei0ee" &&
        sources && core::encodeValue(*sources) == "l7:Tracker3:DHte", "Separate plugin results from peer source selection");
    require(display && display->bytes == "Kept" && (scenario.warning ? !comment : comment && comment->bytes == "Finished"),
        "Keep earlier changes when a plugin option fails and skip the rest of that script");
  }
}

void verifyArchiveScriptPeerSources() {
  struct Scenario {
    std::string_view expression;
    std::string_view expected;
    std::string_view initial = "l7:Tracker3:DHTe";
    int version = 1;
    bool privateTorrent = false;
    bool dhtBackup = true;
    bool warning = false;
  };
  constexpr Scenario scenarios[] = {
    {"AlL", "l7:Tracker8:Incoming9:HolePunche", "l7:Trackere", 1, true},
    {"DHT,peerexchange,tracker,Plugin", "l12:PeerExchange7:Trackere", "l7:Trackere", 2, false, false},
    {"-Tracker,%2BIncoming,unknown", "l3:DHT9:HolePunch8:Incominge", "l7:Tracker3:DHTe",
        1, false, true, true},
    {"-DHT,Tracker", "l7:Trackere", "l7:Tracker3:DHTe", 2, false, true, true},
    {"-Incoming", "l7:Tracker12:PeerExchange9:HolePunche", "le"},
    {"", "le"},
  };
  for (const auto& scenario : scenarios) {
    QTemporaryDir area;
    require(area.isValid(), "Create the isolated archive peer sources profile");
    const auto root = std::filesystem::path(area.path().toStdU16String());
    std::filesystem::create_directory(root / "active");
    std::filesystem::create_directory(root / "dlarchive");
    const auto torrent = std::string("d10:attributesd11:peersources") + std::string(scenario.initial)
        + "17:peersourcesdeniedl6:Plugine7:versioni" + std::to_string(scenario.version)
        + "ee18:azureus_propertiesd17:dht_backup_enable" + (scenario.dhtBackup ? "i1ee" : "i0ee")
        + "4:infod6:lengthi7e4:name11:fixture.bin12:piece lengthi16384e6:pieces20:" + std::string(20, 'p')
        + (scenario.privateTorrent ? "7:privatei1eee" : "ee");
    const auto state = core::Document::parse(torrent);
    require(state.has_value(), "Build the archived peer source state");
    const auto hash = storage::digestOriginalTorrentIdentity(*state).value().originalKey;
    const auto key = hash.bytes();
    const auto identifier = encode({reinterpret_cast<const char*>(key.data()), key.size()});
    write(root / "dlarchive" / (hash.hex() + ".dat"), torrent);
    write(root / "downloads.config", "d9:downloadslee");
    write(root / "biglybt.config", "d" + encode("Peer Source Selection Default.DHT") + "i0ee");
    const auto row = "d8:save_dir" + encode(platform::pathToUtf8(root)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
        + encode(platform::pathToUtf8(root / "fixture.torrent")) + "12:torrent_hash" + identifier + 'e';
    write(root / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + identifier + "1:tl6:Scripteeee");
    const auto script = std::string(R"(plugin("simpleapi,method=setpeersources&peersources=)")
        + std::string(scenario.expression) + R"("))";
    write(root / "tag.config", "d1:3d1:1d1:cd7:eos.scr" + encode(script)
        + "5:pp.32i1ee1:n6:Script1:oleeee");

    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Open the isolated archive peer sources profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Capture archived peer source settings");
    std::vector<storage::Error> warnings;
    const auto restored = storage::restoreArchivedDownload(*lease, hash, {}, nullptr, &*mode, false, nullptr, &warnings);
    if (!restored) { throw std::runtime_error(restored.error().message); }
    require(warnings.size() == (scenario.warning ? 1u : 0u), "Report each failing peer source command once");
    const auto active = core::Document::parse(read(root / "active" / (hash.hex() + ".dat")));
    const auto* attributes = active ? active->find("attributes") : nullptr;
    const auto* sources = attributes ? attributes->find("peersources") : nullptr;
    const auto* denied = attributes ? attributes->find("peersourcesdenied") : nullptr;
    const auto* version = attributes ? attributes->find("version") : nullptr;
    require(sources && core::encodeValue(*sources) == scenario.expected,
        "Restore peer source selection with the original permission rules and command order");
    require(denied && core::encodeValue(*denied) == "l6:Plugine" && version && version->integer == 2,
        "Preserve denied peer sources and upgrade an older saved selection");
  }
}

void verifyArchiveScriptAlerts(bool interrupted) {
  QTemporaryDir area;
  require(area.isValid(),"Create the isolated archive alert profile");
  const std::filesystem::path root(area.path().toStdU16String());
  std::filesystem::create_directories(root/"active");
  std::filesystem::create_directories(root/"dlarchive");
  const auto state="d4:infod6:lengthi7e4:name11:fixture.bin12:piece lengthi16384e6:pieces20:"+std::string(20,'p')+"ee";
  const auto torrent=core::Document::parse(state);
  require(torrent.has_value(),"Read the archived alert torrent identity");
  const auto hash=storage::digestOriginalTorrentIdentity(*torrent).value().originalKey;
  const auto key=hash.bytes();
  const auto id=encode({reinterpret_cast<const char*>(key.data()),key.size()});
  write(root/"dlarchive"/(hash.hex()+".dat"),state);
  write(root/"downloads.config","d9:downloadslee");
  const auto row="d8:save_dir"+encode(platform::pathToUtf8(root))+"9:save_file11:fixture.bin5:statei70e7:torrent"+
      encode(platform::pathToUtf8(root/"fixture.torrent"))+"12:torrent_hash"+id+'e';
  write(root/"dlarchive.config","d5:stubsld2:gm"+row+"4:hash"+id+"1:tl6:Scripteeee");
  const auto script=R"(plugin("simpleapi,method=alert;method=playsound;method=setdownloadattribute&name=displayname&value=Renamed;method=alert&type=error&caption=Report&details=%3Cdetails%3E;method=playsound&file=Custom+sound.wav;method=alert&type=invalid;method=alert&caption=Skipped"))";
  write(root/"tag.config","d1:3d1:1d1:cd7:eos.scr"+encode(script)+"5:pp.32i1ee1:n6:Script1:oleeee");
  auto lease=storage::ProfileLease::acquire(root);
  require(lease.has_value(),"Open the archive alert profile");
  const auto tags=storage::TagManagerStartupMode::capture(*lease);
  require(tags.has_value(),"Load the archive alert assignment script");
  interruptAfter=storage::DownloadArchiveRestoreStage::CatalogPublished;
  std::vector<storage::Error> warnings;
  std::vector<core::ArchiveNotification> notifications;
  const auto restored=storage::restoreArchivedDownload(*lease,hash,{},interrupted?interruptRestore:nullptr,
      &*tags,false,nullptr,&warnings,nullptr,&notifications);
  require(bool(restored)==!interrupted,restored?"Interrupt after archive publication":restored.error().message.c_str());
  require(warnings.size()==1&&warnings.front().code==storage::ErrorCode::InvalidFormat,"Reject an unknown alert type");
  if (interrupted) {
    require(notifications.empty(),"Defer notifications until archive restoration has succeeded");
    const auto recovered=storage::recoverArchiveRestore(*lease);
    require(recovered&&*recovered,"Finish restoring the interrupted original archive");
  } else {
    require(notifications.size()==4,"Return only the notifications before the script error");
    const auto* info=std::get_if<core::ArchiveAlert>(&notifications[0]);
    const auto* defaultSound=std::get_if<core::ArchiveSound>(&notifications[1]);
    const auto* error=std::get_if<core::ArchiveAlert>(&notifications[2]);
    const auto* customSound=std::get_if<core::ArchiveSound>(&notifications[3]);
    require(info&&info->caption.empty()&&info->details=="fixture.bin"&&!info->error,
        "Return the default information alert with the original display name");
    require(error&&error->error&&error->caption=="Report"&&error->details=="Renamed\n\n<details>",
        "Keep the configured caption, severity and details in script order");
    require(defaultSound&&defaultSound->file.empty()&&customSound&&customSound->file=="Custom sound.wav",
        "Return both the original default and the selected local sound");
  }
}

void verifyArchiveAlertDialog() {
  if (QSystemTrayIcon::isSystemTrayAvailable()&&QSystemTrayIcon::supportsMessages()) { return; }
  ui::LibraryWindow window;
  window.beginColumnLayoutSession(1);
  auto packet=std::make_shared<ui::DownloadArchivePacket>();
  packet->session=1;
  packet->notifications={core::ArchiveAlert{"Report","Renamed\n\n<details>",true}};
  window.showDownloadArchive(packet);
  const QPointer<QMessageBox> alert=window.findChild<QMessageBox*>(QStringLiteral("archive-tag-alerts"));
  require(alert&&alert->icon()==QMessageBox::Critical&&alert->textFormat()==Qt::PlainText&&
      alert->text()==QStringLiteral("Report\n\nRenamed\n\n<details>"),"Show the restore alert as plain text on the desktop");
  window.beginColumnLayoutSession(2);
  require(!alert||!alert->isVisible(),"Close old archive alerts when switching profiles");
  window.showDownloadArchive(packet);
  require(!alert||!alert->isVisible(),"Ignore an alert packet from a closed profile");
}

void verifyArchiveScriptFilePriorities() {
  struct Scenario {
    std::string_view arguments;
    compat::FilePolicy expected;
    bool skipped = false;
    bool warning = false;
  };
  constexpr Scenario scenarios[] = {
    {"index=0&name=Priority&value=4", {false, 4}},
    {"index=0&name=other&value=ignored&index=0&name=priority&value=-2", {false, -2}},
    {"index=0&name=priority&value=-2147483648", {false, -2147483647}},
    {"index=0&name=priority&value=4", {true, 0}, true},
    {"index=0&name=priority&value=3&index=1&name=priority&value=0;method=setdownloadattribute&name=displayname&value=unexpected",
        {false, 3}, false, true},
  };
  for (const auto& scenario : scenarios) {
    QTemporaryDir area;
    require(area.isValid(), "Create an isolated archive file-priority profile");
    const std::filesystem::path root(area.path().toStdU16String());
    std::filesystem::create_directory(root / "active");
    std::filesystem::create_directory(root / "dlarchive");
    const auto torrent = "d10:attributesde4:infod6:lengthi7e4:name11:fixture.bin12:piece lengthi16384e6:pieces20:"
        + std::string(20, 'p') + "ee";
    const auto state = core::Document::parse(torrent);
    require(state.has_value(), "Build an archived file-priority state");
    const auto hash = storage::digestOriginalTorrentIdentity(*state).value().originalKey;
    const auto bytes = hash.bytes();
    const auto key = encode({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    write(root / "dlarchive" / (hash.hex() + ".dat"), torrent);
    write(root / "downloads.config", "d9:downloadslee");
    const auto row = "d15:file_priorities" + std::string(scenario.skipped ? "li0ee" : "li-1ee")
        + "8:save_dir" + encode(platform::pathToUtf8(root)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
        + encode(platform::pathToUtf8(root / "fixture.torrent")) + "12:torrent_hash" + key + 'e';
    write(root / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + key + "1:tl6:Scripteeee");
    const auto script = std::string(R"(plugin("simpleapi,method=setdownloadfileattribute&)")
        + std::string(scenario.arguments) + R"("))";
    write(root / "tag.config", "d1:3d1:1d1:cd7:eos.scr" + encode(script)
        + "5:pp.32i1ee1:n6:Script1:oleeee");
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Open the isolated archive file-priority profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Capture archived file-priority settings");
    std::vector<storage::Error> warnings;
    const auto restored = storage::restoreArchivedDownload(*lease, hash, {}, nullptr, &*mode, false, nullptr, &warnings);
    if (!restored) { throw std::runtime_error(restored.error().message); }
    require(warnings.size() == (scenario.warning ? 1u : 0u), "Report an invalid archived file index");
    const auto inventory = core::Document::parse(read(root / "downloads.config"));
    const auto* downloads = inventory ? inventory->find("downloads") : nullptr;
    require(downloads && downloads->children.size() == 1, "Read the restored file-priority inventory");
    const auto policies = compat::originalFilePolicy(downloads->children.front(), 1);
    require(policies && policies->size() == 1 && policies->front() == scenario.expected,
        "Restore the signed priority while preserving the file selection");
    require(read(root / "active" / (hash.hex() + ".dat")) == torrent,
        "Priority-only commands preserve the torrent state and abort later edits after an invalid index");
  }
}

enum class ArchiveFileSelectionTest { Skip, RoundTrip, Partial, Invalid, CompletedStep, Nested, Foreign };

void interruptSelectionBeforeFiles(storage::FileOperationStage stage) {
  if (stage == storage::FileOperationStage::JournalSynced) { throw std::runtime_error("Interrupted file selection"); }
}

void verifyArchiveFileSelection(ArchiveFileSelectionTest test) {
  QTemporaryDir area;
  require(area.isValid(), "Create an isolated archive file selection profile");
  const std::filesystem::path base(area.path().toStdU16String());
  const auto profile = base / "profile";
  const auto payload = base / "payload";
  const auto file = payload / "fixture.bin";
  const auto skippedFile = payload / ".dnd" / "fixture.bin";
  for (const auto& path : {profile / "active", profile / "dlarchive", payload}) {
    std::filesystem::create_directories(path);
  }
  write(file, "payload");
  const auto info = "d6:lengthi7e4:name11:fixture.bin12:piece lengthi16384e6:pieces20:" + std::string(20, 'p') + 'e';
  const auto torrent = "d10:attributesd6:dnd_sf4:.dnd5:flagsi0e10:storetypesl1:Lee4:info" + info + 'e';
  const auto state = core::Document::parse(torrent);
  require(state.has_value(), "Read the archive file selection fixture");
  const auto hash = storage::digestOriginalTorrentIdentity(*state).value().originalKey;
  const auto bytes = hash.bytes();
  const auto key = encode({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
  write(profile / "dlarchive" / (hash.hex() + ".dat"), torrent);
  write(profile / "downloads.config", "d9:downloadslee");
  const auto metadata = base / "fixture.torrent";
  write(metadata, "d4:info" + info + 'e');
  const auto row = "d15:file_prioritiesli-1ee8:save_dir" + encode(platform::pathToUtf8(payload))
      + "9:save_file11:fixture.bin5:statei70e7:torrent" + encode(platform::pathToUtf8(metadata))
      + "12:torrent_hash" + key + 'e';
  write(profile / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + key + "1:tl6:Scripteeee");
  const auto arguments = [&]() -> std::string_view {
    switch (test) {
      case ArchiveFileSelectionTest::RoundTrip:
        return "index=0&name=priority&value=3&index=0&name=skipped&value=y"
               "&index=0&name=priority&value=-4&index=0&name=skipped&value=N";
      case ArchiveFileSelectionTest::Partial:
        return "index=0&name=skipped&value=1&index=9&name=skipped&value=0;method=setdownloadattribute&name=usercomment&value=unexpected";
      case ArchiveFileSelectionTest::Invalid:
        return "index=0&name=skipped&value=invalid;method=setdownloadattribute&name=usercomment&value=unexpected";
      default: return "index=0&name=skipped&value=y";
    }
  }();
  const auto script = std::string(R"(plugin("simpleapi,method=setdownloadfileattribute&)") + std::string(arguments) + R"("))";
  write(profile / "tag.config", "d1:3d1:1d1:cd7:eos.scr" + encode(script) + "5:pp.32i1ee1:n6:Script1:oleeee");

  const bool nested = test == ArchiveFileSelectionTest::Nested || test == ArchiveFileSelectionTest::Foreign;
  const bool interrupted = nested || test == ArchiveFileSelectionTest::CompletedStep;
  {
    auto lease = storage::ProfileLease::acquire(profile);
    require(lease.has_value(), "Open the archive file selection profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Load the archived file selection script");
    interruptAfter = nested ? storage::DownloadArchiveRestoreStage::TagMovesReady : storage::DownloadArchiveRestoreStage::TagMoveCompleted;
    std::vector<storage::Error> warnings;
    const auto result = storage::restoreArchivedDownload(*lease, hash, {}, interrupted ? interruptRestore : nullptr,
        &*mode, false, nullptr, &warnings);
    require(result.has_value() != interrupted, result ? "Interrupt the archived file action" : result.error().message.c_str());
    require(storage::hasPendingArchiveRestore(*lease) == interrupted, "Keep unfinished archive file actions");
    if (!interrupted) {
      const bool invalid = test == ArchiveFileSelectionTest::Partial || test == ArchiveFileSelectionTest::Invalid;
      require(warnings.size() == (invalid ? 1u : 0u), warnings.empty() ? "Expected an archived script warning" : warnings.front().message.c_str());
    }
  }

  if (interrupted) {
    auto lease = storage::ProfileLease::acquire(profile);
    require(lease.has_value(), "Reopen the archived file selection profile");
    if (nested) {
      const bool foreign = test == ArchiveFileSelectionTest::Foreign;
      const auto inventory = core::Document::parse(read(profile / "downloads.config"));
      require(inventory && inventory->find("downloads") && !inventory->find("downloads")->children.empty(),
          "Read the freshly restored file selection row");
      const auto saved = core::encodeValue(inventory->find("downloads")->children.front());
      const std::array policies{compat::FilePolicy{!foreign, 0}};
      const auto policy = compat::encodeOriginalFilePolicy(policies);
      require(saved && policy, "Encode the selected file and its inventory scope");
      const std::array<std::uint8_t,1> changed{1};
      storage::FileOperationRequest request{hash, storage::FileOperationKind::SetFilePolicies, {}, *policy, *saved};
      request.postSkipIntentEncoding = compat::encodeOriginalFileSelectionIntent(changed, !foreign).value();
      auto prepared = storage::prepareFileOperation(*lease, request);
      require(prepared.has_value(), prepared ? "Prepare the nested file selection" : prepared.error().message.c_str());
      const auto approved = storage::confirmFileOperation(*prepared, prepared->preview().approvalScopeDigest, false);
      require(approved.has_value(), "Confirm the isolated file selection fixture");
      require(!storage::applyFileOperation(*lease, std::move(*prepared), *approved, interruptSelectionBeforeFiles)
          && storage::hasPendingFileOperation(*lease), "Retain the nested selection before payload changes");
      if (foreign) {
        const auto refused = storage::recoverArchiveRestore(*lease);
        require(!refused && refused.error().code == storage::ErrorCode::Conflict && read(file) == "payload",
            "Refuse a conflicting selection for the same torrent and file");
        require(storage::recoverFileOperation(*lease).has_value(), "Settle the explicitly prepared test request");
      }
    } else {
      require(read(skippedFile) == "payload" && !std::filesystem::exists(file), "Finish the DND move before interruption");
    }
    const auto recovered = storage::recoverArchiveRestore(*lease);
    require(recovered && *recovered && !storage::hasPendingArchiveRestore(*lease) && !storage::hasPendingFileOperation(*lease),
        recovered ? "Complete the archive selection after recovery" : recovered.error().message.c_str());
  }

  const bool skipped = test != ArchiveFileSelectionTest::RoundTrip && test != ArchiveFileSelectionTest::Invalid;
  require(read(skipped ? skippedFile : file) == "payload" && !std::filesystem::exists(skipped ? file : skippedFile),
      "Leave the intact payload at the selected original path");
  const auto inventory = core::Document::parse(read(profile / "downloads.config"));
  require(inventory && inventory->find("downloads") && inventory->find("downloads")->children.size() == 1,
      "Read the restored file selection inventory");
  const auto policies = compat::originalFilePolicy(inventory->find("downloads")->children.front(), 1);
  require(policies && policies->front() == compat::FilePolicy{skipped, test == ArchiveFileSelectionTest::RoundTrip ? -4 : 0},
      "Restore the selected file and its signed priority");
  const auto active = core::Document::parse(read(profile / "active" / (hash.hex() + ".dat")));
  const auto* attributes = active ? active->find("attributes") : nullptr;
  require(attributes && !attributes->find("comment"), "A failing script stops at its first bad file selection");
}

void verifyArchiveIpFilterScript() {
  constexpr auto disable = core::OriginalDisableIpFilterDownloadFlag;
  constexpr auto other = std::numeric_limits<std::int64_t>::min() | core::OriginalSequentialDownloadFlag;
  const auto flags = [](std::int64_t value) { return "d5:flagsi" + std::to_string(value) + "ee"; };
  struct Scenario {
    const char* label;
    std::optional<std::string> attributes;
    std::string_view inputs;
    std::optional<std::int64_t> expected;
    bool warn = false;
    bool interrupt = false;
  };
  const Scenario scenarios[] = {
    {"Insert omitted flag", "de", "n", disable},
    {"Insert omitted attributes and flag", std::nullopt, "n", disable},
    {"Enable with omitted attributes", std::nullopt, "y", 0},
    {"Clear the only flag", flags(disable), "y", 0},
    {"Preserve the signed unrelated flags", flags(other | disable), "n y", other},
    {"Replay a disable after an enable", flags(other | disable), "y n", other | disable, false, true},
    {"Replay a newly inserted flag", "de", "n", disable, false, true},
    {"Preserve previous command and warn on invalid boolean", flags(other), "n invalid y", other | disable, true},
    {"Reject corrupt archived flags", "d5:flags3:bade", "n", std::nullopt},
  };
  for (const auto& scenario : scenarios) try {
    QTemporaryDir area;
    require(area.isValid(), "Create an isolated archive IP filter profile");
    const std::filesystem::path root(area.path().toStdU16String());
    std::filesystem::create_directory(root / "active");
    std::filesystem::create_directory(root / "dlarchive");
    const auto state = "d" + (scenario.attributes ? "10:attributes" + *scenario.attributes : std::string{})
        + "4:infod6:lengthi7e4:name11:fixture.bin12:piece lengthi16384e6:pieces20:" + std::string(20, 'p') + "ee";
    const auto document = core::Document::parse(state);
    require(document.has_value(), "Parse the archive IP filter fixture");
    const auto hash = storage::digestOriginalTorrentIdentity(*document).value().originalKey;
    const auto key = hash.bytes();
    const auto identifier = encode({reinterpret_cast<const char*>(key.data()), key.size()});
    const auto source = root / "dlarchive" / (hash.hex() + ".dat");
    const auto destination = root / "active" / (hash.hex() + ".dat");
    const auto inventory = root / "downloads.config";
    const std::string emptyInventory = "d9:downloadslee";
    const auto row = "d8:save_dir" + encode(platform::pathToUtf8(root))
        + "9:save_file11:fixture.bin5:statei70e7:torrent" + encode(platform::pathToUtf8(root / "fixture.torrent"))
        + "12:torrent_hash" + identifier + 'e';
    const auto catalog = "d5:stubsld2:gm" + row + "4:hash" + identifier + "1:tl6:Scripteeee";
    write(source, state);
    write(inventory, emptyInventory);
    write(root / "dlarchive.config", catalog);
    std::string command = "plugin(simpleapi,";
    auto arguments = scenario.inputs;
    while (!arguments.empty()) {
      const auto end = arguments.find(' ');
      command += "method=setdownloadattribute&name=ipfilterenable&value=";
      command += arguments.substr(0, end);
      arguments.remove_prefix(end == std::string_view::npos ? arguments.size() : end + 1);
      if (!arguments.empty()) { command += ';'; }
    }
    command += ')';
    write(root / "tag.config", "d1:3d1:1d1:cd7:eos.scr" + encode(command) + "5:pp.32i1ee1:n6:Script1:oleeee");
    {
      auto lease = storage::ProfileLease::acquire(root);
      require(lease.has_value(), "Open the isolated IP filter profile");
      const auto mode = storage::TagManagerStartupMode::capture(*lease);
      require(mode.has_value(), "Capture the IP filter script startup mode");
      interruptAfter = storage::DownloadArchiveRestoreStage::StatePublished;
      std::vector<storage::Error> warnings;
      const auto result = storage::restoreArchivedDownload(*lease, hash, {}, scenario.interrupt ? interruptRestore : nullptr,
          &*mode, false, nullptr, &warnings);
      if (!scenario.expected) {
        require(!result && result.error().code == storage::ErrorCode::InvalidFormat && !std::filesystem::exists(destination)
            && !storage::hasPendingArchiveRestore(*lease) && read(inventory) == emptyInventory && read(source) == state
            && read(root / "dlarchive.config") == catalog, "Corrupt flags must leave the archive and inventory intact");
        continue;
      }
      if (!result && !scenario.interrupt) { throw std::runtime_error(result.error().message); }
      require(result.has_value() != scenario.interrupt && storage::hasPendingArchiveRestore(*lease) == scenario.interrupt,
          "Restore the archive or leave a replayable state publication");
      require(scenario.warn ? warnings.size() == 1 && warnings.front().code == storage::ErrorCode::InvalidFormat : warnings.empty(),
          "An invalid script argument warns and stops later commands");
    }
    if (scenario.interrupt) {
      auto lease = storage::ProfileLease::acquire(root);
      require(lease.has_value() && storage::recoverArchiveRestore(*lease) == true, "Replay the published archived flags");
    }
    const auto restored = core::Document::parse(read(destination));
    require(restored && core::originalDownloadFlags(restored->find("attributes")) == scenario.expected,
        "Restore the original signed download flags and inverse IP filter bit");
    require(!std::filesystem::exists(source), "Retire the original archive after publication");
  } catch (const std::exception& error) {
    throw std::runtime_error(std::string(scenario.label) + ": " + error.what());
  }
}

enum class ArchiveCategoryTest { Create, Existing, Clear, Recover, Foreign };

void verifyArchiveCategoryScript(ArchiveCategoryTest test) {
  QTemporaryDir area;
  require(area.isValid(), "Create the isolated archive category profile");
  const std::filesystem::path root(area.path().toStdU16String());
  std::filesystem::create_directory(root / "active");
  std::filesystem::create_directory(root / "dlarchive");
  const auto state = "d10:attributesd8:category4:Kepte4:infod6:lengthi7e4:name11:fixture.bin12:piece lengthi16384e6:pieces20:"
      + std::string(20, 'p') + "ee";
  const auto document = core::Document::parse(state);
  require(document.has_value(), "Parse the archive category test torrent");
  const auto hash = storage::digestOriginalTorrentIdentity(*document).value().originalKey;
  const auto key = hash.bytes();
  const auto identifier = encode({reinterpret_cast<const char*>(key.data()), key.size()});
  const auto source = root / "dlarchive" / (hash.hex() + ".dat");
  const auto destination = root / "active" / (hash.hex() + ".dat");
  const auto definitions = root / "categories.config";
  const std::string before = "d10:categoriesld4:attrde4:name4:Keptee7:unknown3:rawe";
  write(source, state);
  write(root / "downloads.config", "d9:downloadslee");
  write(definitions, before);
  const auto row = "d8:save_dir" + encode(platform::pathToUtf8(root)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
      + encode(platform::pathToUtf8(root / "fixture.torrent")) + "12:torrent_hash" + identifier + 'e';
  write(root / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + identifier + "1:tl6:Scripteeee");
  const auto command = test == ArchiveCategoryTest::Existing ? "method=setcategory&category=Kept"
      : test == ArchiveCategoryTest::Clear ? "method=setcategory&category="
      : "method=addcategory&category=Added+first;method=setcategory&tag=Picked";
  write(root / "tag.config", "d1:3d1:1d1:cd7:eos.scr" + encode("plugin(simpleapi," + std::string(command) + ')')
      + "5:pp.32i1ee1:n6:Script1:oleeee");
  const bool interrupted = test == ArchiveCategoryTest::Recover || test == ArchiveCategoryTest::Foreign;
  interruptAfter = test == ArchiveCategoryTest::Foreign ? storage::DownloadArchiveRestoreStage::InventoryPublished
      : storage::DownloadArchiveRestoreStage::CategoriesPublished;
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Open the isolated category profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Capture the category script startup mode");
    std::vector<storage::Error> warnings;
    const auto result = storage::restoreArchivedDownload(*lease, hash, {}, interrupted ? interruptRestore : nullptr,
        &*mode, false, nullptr, &warnings);
    if (!result && !interrupted) { throw std::runtime_error(result.error().message); }
    require(warnings.empty() && result.has_value() != interrupted, "Restore executes the category script once");
    require(storage::hasPendingArchiveRestore(*lease) == interrupted, "Track the category change in the archive journal");
  }
  if (interrupted) {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Reopen the interrupted category profile");
    if (test == ArchiveCategoryTest::Foreign) {
      const std::string foreign = "d7:unknown7:foreigne";
      write(definitions, foreign);
      require(!storage::recoverArchiveRestore(*lease) && read(definitions) == foreign && std::filesystem::exists(source),
          "Preserve unrelated category definitions and the archived source after interrupted restore");
      return;
    }
    const auto published = read(definitions);
    require(storage::recoverArchiveRestore(*lease) == true && read(definitions) == published,
        "A replay preserves already published category definitions");
  }
  require(!std::filesystem::exists(source), "Restored category is visible before retiring the archive source");
  const auto saved = core::readSavedCategories(read(definitions));
  require(saved && saved->source->find("unknown")->bytes == "raw", "Preserve unrelated category fields");
  const auto assignment = core::readSavedCategoryAssignment(read(definitions), read(destination));
  require(assignment.has_value(), "Read the real restored category assignment");
  if (test == ArchiveCategoryTest::Clear || test == ArchiveCategoryTest::Existing) {
    require(read(definitions) == before && (test == ArchiveCategoryTest::Clear ? !assignment->declaredName
        : assignment->resolved && assignment->declaredName == "Kept"), "Use or clear the existing category definition");
  } else {
    std::vector<std::string> names;
    for (const auto& category : saved->categories) {
      if (category.kind == core::SavedCategoryKind::User) { names.push_back(category.name); }
    }
    require(names == std::vector<std::string>{"Kept", "Added first", "Picked"},
        "Create both categories in script order");
    require(assignment->resolved && assignment->declaredName == "Picked", "Assign the final category");
  }
}

enum class ArchiveTrackerTest { HostFirst, PublishFirst, Cascade, Private, Disabled, Existing, Recovery, Foreign };

void verifyArchiveTrackerActions(ArchiveTrackerTest test) {
  QTemporaryDir area;
  require(area.isValid(), "Create the isolated archive tracker profile");
  const std::filesystem::path root(area.path().toStdU16String());
  std::filesystem::create_directory(root / "active");
  std::filesystem::create_directory(root / "dlarchive");
  const auto torrent = "d10:attributesd8:networksl" + std::string(test == ArchiveTrackerTest::Private ? "3:I2P" : "6:Public")
      + "ee4:infod6:lengthi7e4:name11:fixture.bin12:piece lengthi16384e6:pieces20:" + std::string(20, 'p') + "ee";
  const auto document = core::Document::parse(torrent);
  const auto hash = storage::digestOriginalTorrentIdentity(*document).value().originalKey;
  const auto key = hash.bytes();
  const auto identifier = encode({reinterpret_cast<const char*>(key.data()), key.size()});
  const auto source = root / "dlarchive" / (hash.hex() + ".dat");
  const auto trackerPath = root / "tracker.config";
  const auto trackerBefore = test == ArchiveTrackerTest::Existing
      ? "d8:torrentsld4:hash" + identifier + "6:statusi3e4:note8:retainedeee" : "d7:unknown3:rawe";
  write(source, torrent);
  write(root / "downloads.config", "d9:downloadslee");
  write(trackerPath, trackerBefore);
  const auto row = "d8:save_dir" + encode(platform::pathToUtf8(root)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
      + encode(platform::pathToUtf8(root / "fixture.torrent")) + "12:torrent_hash" + identifier + 'e';
  const auto tags = test == ArchiveTrackerTest::PublishFirst ? "7:Publish4:Both" : test == ArchiveTrackerTest::Cascade ? "7:Cascade"
      : test == ArchiveTrackerTest::Disabled ? "8:Disabled" : "4:Both7:Publish";
  write(root / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + identifier + "1:tl" + tags + "eeee");
  write(root / "tag.config", "d1:3d1:1d1:cd7:pp.4096i1e7:pp.8192i1ee1:n4:Both1:olee"
      "1:2d1:cd7:pp.8192i1ee1:n7:Publish1:olee1:3d1:cd7:pp.4096i0e7:pp.8192i0ee1:n8:Disabled1:olee"
      "1:4d1:cd6:eos.atl" + encode(std::to_string((3LL << 32) | 1)) + "e7:pp.2048i1ee1:n7:Cascade1:oleeee");
  const bool interrupted = test == ArchiveTrackerTest::Recovery || test == ArchiveTrackerTest::Foreign;
  interruptAfter = test == ArchiveTrackerTest::Recovery ? storage::DownloadArchiveRestoreStage::TrackerPublished
      : storage::DownloadArchiveRestoreStage::InventoryPublished;
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Open the isolated archive tracker profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Capture archive tracker settings");
    std::optional<storage::ArchiveTrackerChange> change;
    std::vector<storage::Error> warnings;
    const auto restored = storage::restoreArchivedDownload(*lease, hash, {}, interrupted ? interruptRestore : nullptr,
        &*mode, false, nullptr, &warnings, &change);
    if (!restored && !interrupted) { throw std::runtime_error(restored.error().message); }
    require(restored.has_value() != interrupted && storage::hasPendingArchiveRestore(*lease) == interrupted,
        "Tracker action follows archive transaction fate");
    if (!interrupted) {
      const auto changes = test != ArchiveTrackerTest::Disabled;
      require(change.has_value() == changes && (!change || (change->before == trackerBefore && change->after == read(trackerPath))),
          "Return the exact accepted tracker change");
      if (change) {
        require(change->addAnnounceAfterPublish == (test == ArchiveTrackerTest::PublishFirst || test == ArchiveTrackerTest::Existing),
            "Preserve the Host announce action when a preceding Publish owns the tracker row");
      }
      require(warnings.size() == (test == ArchiveTrackerTest::Private ? 1 : 0), "Report private Host refusal while allowing Publish");
    }
  }
  if (interrupted) {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Reopen the archive tracker profile");
    if (test == ArchiveTrackerTest::Foreign) {
      write(trackerPath, "d7:unknown7:foreigne");
      require(!storage::recoverArchiveRestore(*lease) && std::filesystem::exists(source)
          && read(trackerPath) == "d7:unknown7:foreigne", "Refuse a changed tracker image without retiring the archive source");
      return;
    }
    const auto bytes = read(trackerPath);
    const auto completed = storage::recoverArchiveRestore(*lease);
    require(completed == true && !storage::hasPendingArchiveRestore(*lease) && read(trackerPath) == bytes,
        "Recovery keeps the one already published tracker row byte for byte");
  }
  require(!std::filesystem::exists(source), "Retire the restored archive after publishing its tracker action");
  const auto trackerAfter = read(trackerPath);
  if (test == ArchiveTrackerTest::Disabled || test == ArchiveTrackerTest::Existing) {
    require(trackerAfter == trackerBefore, "Disabled actions and previously tracked identities leave the saved tracker unchanged");
    return;
  }
  const auto saved = core::readSavedHosting(core::Document::parse(trackerAfter).value());
  require(saved && saved->records.size() == 1 && saved->source->find("unknown")->bytes == "raw",
      "Append one record without losing unrelated tracker settings");
  const auto& tracked = saved->records.front();
  require(tracked.hash == std::string_view(reinterpret_cast<const char*>(key.data()), key.size()) && tracked.persistent == true
      && tracked.passive == false && tracked.status == (test == ArchiveTrackerTest::PublishFirst || test == ArchiveTrackerTest::Private ? 3 : 2)
      && tracked.dateAdded.value_or(0) > 0 && !tracked.torrentFile, "Save the original active Host or Publish fields");
  const auto memberships = core::readSavedDownloadTags(read(root / "tag.config"));
  require(memberships && std::ranges::any_of(memberships->tags, [&](const auto& tag) {
    return tag.id == 1 && std::ranges::find(tag.uniqueHashes, hash) != tag.uniqueHashes.end();
  }), "Keep the tag membership that requested the tracker action");
}

enum class TagMoveTest { Complete, CompletedStep, StagedCheckpoint, Relocation, ForeignRelocation };

void interruptRelocation(storage::FileOperationStage stage) {
  if (stage == storage::FileOperationStage::DestinationPublished) { throw std::runtime_error("Interrupted tag relocation"); }
}

void interruptCaseRename(storage::FileOperationStage stage) {
  if (stage == storage::FileOperationStage::CaseRenameStaged) { throw std::runtime_error("Interrupted case rename"); }
}

enum class ArchivePathTest { SingleMove, SingleRetarget, SingleSame, MultiMove, MultiRetarget, Sibling,
    Oversized, CompletedStep, Nested, Foreign, SingleCase, MultiCase, InterruptedCase };

void verifyArchiveFilePath(ArchivePathTest test) {
  namespace fs = std::filesystem;
  QTemporaryDir area;
  require(area.isValid(), "Create an isolated archive data path profile");
  const auto base = platform::pathFromUtf8(area.path().toUtf8().toStdString());
  const auto profile = base / "profile";
  const auto payload = base / "payload";
  const bool multi = test == ArchivePathTest::MultiMove || test == ArchivePathTest::MultiRetarget ||
      test == ArchivePathTest::Sibling || test == ArchivePathTest::MultiCase;
  const bool caseRename = test == ArchivePathTest::SingleCase || test == ArchivePathTest::MultiCase ||
      test == ArchivePathTest::InterruptedCase;
  const auto source = (multi ? payload / "bundle" : payload) / "first.bin";
  const auto sibling = payload / "bundle" / "second.bin";
  const auto target = test == ArchivePathTest::SingleSame ? source : test == ArchivePathTest::Sibling ? sibling :
      caseRename ? source.parent_path() / "FIRST.BIN" : base / "new" / "data" / fs::path(u"renamed-\u0444&.bin");
  const bool occupied = test == ArchivePathTest::SingleRetarget || test == ArchivePathTest::MultiRetarget ||
      test == ArchivePathTest::Oversized;
  for (const auto& path : {profile / "active", profile / "dlarchive", source.parent_path()}) {
    fs::create_directories(path);
  }
  write(source, "payload");
  const bool aliased = caseRename && fs::exists(target);
  if (multi) { write(sibling, "second"); }
  const std::string_view occupant = test == ArchivePathTest::Oversized ? "large occupant" : "foreign";
  if (occupied) {
    fs::create_directories(target.parent_path());
    write(target, occupant);
  }
  const std::string geometry = multi ?
      "5:filesld6:lengthi7e4:pathl9:first.bineed6:lengthi6e4:pathl10:second.bineee4:name6:bundle" :
      "6:lengthi7e4:name9:first.bin";
  const auto info = 'd' + geometry + "12:piece lengthi16384e6:pieces20:" + std::string(20, 'p') + 'e';
  const auto torrent = "d10:attributesd5:flagsi0e10:storetypesl1:L" + std::string(multi ? "1:L" : "") + "ee4:info" + info + 'e';
  const auto document = core::Document::parse(torrent);
  require(document.has_value(), "Read the archive data path identity");
  const auto hash = storage::digestOriginalTorrentIdentity(*document).value().originalKey;
  const auto digest = hash.bytes();
  const auto id = encode({reinterpret_cast<const char*>(digest.data()), digest.size()});
  const auto metadata = base / "fixture.torrent";
  write(metadata, "d4:info" + info + 'e');
  write(profile / "dlarchive" / (hash.hex() + ".dat"), torrent);
  write(profile / "downloads.config", "d9:downloadslee");
  const auto row = "d8:save_dir" + encode(platform::pathToUtf8(payload))
      + "9:save_file" + encode(multi ? "bundle" : "first.bin") + "5:statei70e7:torrent"
      + encode(platform::pathToUtf8(metadata)) + "12:torrent_hash" + id + 'e';
  write(profile / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + id + "1:tl6:Scripteeee");
  const auto pathArgument = QUrl::toPercentEncoding(QString::fromUtf8(platform::pathToUtf8(target)));
  const auto script = std::string(R"(plugin("simpleapi,method=setdownloadfileattribute&index=0&name=DaTaPaTh&value=)")
      + pathArgument.toStdString() + R"(&index=0&name=priority&value=3;method=setdownloadattribute&name=usercomment&value=retained"))";
  write(profile / "tag.config", "d1:3d1:1d1:cd7:eos.scr" + encode(script) + "5:pp.32i1ee1:n6:Script1:oleeee");
  const bool refused = test == ArchivePathTest::Sibling || test == ArchivePathTest::Oversized;
  const bool nested = test == ArchivePathTest::Nested || test == ArchivePathTest::Foreign ||
      test == ArchivePathTest::InterruptedCase;
  const bool interrupted = nested || test == ArchivePathTest::CompletedStep;
  {
    auto lease = storage::ProfileLease::acquire(profile);
    require(lease.has_value(), "Open the archive data path profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Read the archived file path script");
    interruptAfter = nested ? storage::DownloadArchiveRestoreStage::TagMovesReady :
        storage::DownloadArchiveRestoreStage::TagMoveCompleted;
    std::vector<storage::Error> warnings;
    const auto result = storage::restoreArchivedDownload(*lease, hash, {}, interrupted ? interruptRestore : nullptr,
        &*mode, false, nullptr, &warnings);
    require(result.has_value() != interrupted, result ? "Interrupt the archived file path" : result.error().message.c_str());
    require(storage::hasPendingArchiveRestore(*lease) == interrupted, "Keep unfinished archive file path actions");
    if (!interrupted) {
      require(warnings.size() == (refused ? 1u : 0u),
          warnings.empty() ? "Expected a path collision warning" : warnings.front().message.c_str());
    }
  }
  if (interrupted) {
    auto lease = storage::ProfileLease::acquire(profile);
    require(lease.has_value(), "Reopen the archive data path profile");
    if (nested) {
      const bool foreign = test == ArchivePathTest::Foreign;
      storage::FileOperationRequest request{hash, storage::FileOperationKind::MoveFile};
      request.fileIndex = 0;
      request.fileDestination = foreign ? base / "foreign.bin" : target;
      request.updateSingleFileSaveRoot = true;
      auto prepared = storage::prepareFileOperation(*lease, request);
      require(prepared.has_value(), prepared ? "Prepare the archived path recovery fixture" : prepared.error().message.c_str());
      const auto approved = storage::confirmFileOperation(*prepared, prepared->preview().approvalScopeDigest, false);
      require(approved.has_value(), "Confirm the isolated archive path fixture");
      const auto stop = aliased ? interruptCaseRename : interruptRelocation;
      require(!storage::applyFileOperation(*lease, std::move(*prepared), *approved, stop)
          && storage::hasPendingFileOperation(*lease), "Interrupt the file path operation with a durable journal");
      if (aliased) {
        require(!fs::exists(source)&&!fs::exists(target), "Interrupt after moving the file to its staging name");
        write(target, "foreign");
        const auto conflict = storage::recoverArchiveRestore(*lease);
        require(!conflict&&conflict.error().code==storage::ErrorCode::Conflict&&read(target)=="foreign",
            "Refuse a new file at the case-rename destination during recovery");
        fs::remove(target);
      }
      if (foreign) {
        const auto conflict = storage::recoverArchiveRestore(*lease);
        require(!conflict && conflict.error().code == storage::ErrorCode::Conflict && read(source) == "payload",
            "Refuse a different path operation for the same torrent and file");
        require(storage::recoverFileOperation(*lease).has_value(), "Finish the separately confirmed path transaction");
      }
    } else {
      require(read(target) == "payload" && !fs::exists(source), "Commit the new path before the archive checkpoint");
    }
    const auto recovered = storage::recoverArchiveRestore(*lease);
    require(recovered && *recovered && !storage::hasPendingArchiveRestore(*lease) && !storage::hasPendingFileOperation(*lease),
        recovered ? "Complete the archived data path transaction" : recovered.error().message.c_str());
  }
  if (occupied) { require(read(target) == occupant, "Preserve pre-existing target data"); }
  if (occupied || refused || test == ArchivePathTest::SingleSame) {
    require(read(source) == "payload", "Preserve the source of a retarget, identity operation or rejected move");
  } else if (caseRename) {
    const auto exactName = [&](const fs::path& path) {
      return std::ranges::any_of(fs::directory_iterator(path.parent_path()), [&](const auto& entry) {
        return entry.path().filename() == path.filename();
      });
    };
    require(read(target)=="payload"&&exactName(target)&&!exactName(source), "Preserve bytes and apply the requested case on disk");
  } else {
    require(read(target) == "payload" && !fs::exists(source), "Move the original payload intact");
  }
  if (multi) { require(read(sibling) == "second", "Preserve the unselected file"); }
  const auto inventory = core::Document::parse(read(profile / "downloads.config"));
  const auto saved = inventory ? core::readLibrary(*inventory) : std::unexpected(core::LibraryError::Root);
  require(saved && saved->downloads.size() == 1, "Read the restored data path inventory");
  const auto& selected = saved->downloads.front();
  const auto expected = multi ? payload / "bundle" : refused ? source : target;
  require(selected.saveFile && platform::pathFromUtf8(selected.saveDirectory) / platform::pathFromUtf8(*selected.saveFile) == expected,
      "Update the save root only for a successful single-file move or retarget");
  const auto active = core::Document::parse(read(profile / "active" / (hash.hex() + ".dat")));
  const auto* attributes = active ? active->find("attributes") : nullptr;
  const auto* links = attributes ? attributes->find("filelinks2") : nullptr;
  const auto* comment = attributes ? attributes->find("comment") : nullptr;
  require(comment && comment->bytes == "retained", "Keep the later action when a path cannot be selected");
  if (multi && !refused) {
    require(links && links->children.size() == 1 && links->children.front().bytes ==
        "0\n" + platform::pathToUtf8(source) + '\n' + platform::pathToUtf8(target), "Save only the selected multi-file link");
  } else {
    require(!links || links->children.empty(), "Keep the ordinary single-file mapping and rejected paths");
  }
  const auto policy = compat::originalFilePolicy(inventory->find("downloads")->children.front(), multi ? 2 : 1);
  require(policy && policy->front() == compat::FilePolicy{false, 3}, "Apply the following original priority action");
}

enum class ArchiveSaveNameTest { SingleSuffix, SingleOccupied, SingleRecovered, Folder, FolderCollision, FolderRecovered, FolderCheckpointed };

void interruptArchiveRenameAtInventory(storage::FileOperationStage stage) {
  if (stage==storage::FileOperationStage::InventoryPublished) { throw std::runtime_error("Interrupted save rename"); }
}

void verifyArchiveSaveName(ArchiveSaveNameTest test) {
  QTemporaryDir work;
  require(work.isValid(),"Create the isolated archive save name fixture");
  const auto base=platform::pathFromUtf8(work.path().toUtf8().toStdString());
  const auto profile=base/"profile";
  const auto data=base/"data";
  const bool multi=test!=ArchiveSaveNameTest::SingleSuffix&&test!=ArchiveSaveNameTest::SingleRecovered&&test!=ArchiveSaveNameTest::SingleOccupied;
  const bool collision=test==ArchiveSaveNameTest::FolderCollision;
  const bool retarget=test==ArchiveSaveNameTest::SingleOccupied;
  const bool nested=test==ArchiveSaveNameTest::SingleRecovered||test==ArchiveSaveNameTest::FolderRecovered;
  const bool checkpointed=test==ArchiveSaveNameTest::FolderCheckpointed;
  const auto oldRoot=data/(multi?"bundle":"first.bin");
  const auto newName=multi?"renamed":"renamed.bin";
  const auto newRoot=data/(multi?"renamed":"renamed.bin.part");
  const auto source=multi?oldRoot/"first.bin":data/"first.bin.part";
  const auto target=multi?newRoot/"first.bin":newRoot;
  const auto linked=multi?data/"independent.bin":source;
  for (const auto& directory:{profile/"active",profile/"dlarchive",source.parent_path()}) {
    std::filesystem::create_directories(directory);
  }
  write(source,"payload");
  if (retarget) { write(target,"foreign"); }
  if (multi) {
    std::filesystem::create_directories(newRoot);
    write(linked,"second");
    write(oldRoot/"untracked.txt","old extras");
    write(newRoot/"untracked.txt","new extras");
    if (collision) { write(target,"occupier"); }
  }
  const auto relative=multi?oldRoot/"second.bin":oldRoot;
  const auto link=std::string(multi?"1\n":"0\n")+platform::pathToUtf8(relative)+'\n'+platform::pathToUtf8(linked);
  const auto geometry=multi?
      "5:filesld6:lengthi7e4:pathl9:first.bineed6:lengthi6e4:pathl10:second.bineee4:name6:bundle":
      "6:lengthi7e4:name9:first.bin";
  const auto info='d'+std::string(geometry)+"12:piece lengthi16384e6:pieces20:"+std::string(20,'p')+'e';
  const auto state="d10:attributesd10:filelinks2l"+encode(link)+"e5:flagsi0e"+
      (multi?"":"16:incompfilesuffix5:.part")+"10:parametersd8:dndflagsi0ee10:storetypesl1:L"+(multi?"1:L":"")+"ee4:info"+info+'e';
  const auto document=core::Document::parse(state);
  require(document.has_value(),"Read archive save name fixture identity");
  const auto hash=storage::digestOriginalTorrentIdentity(*document).value().originalKey;
  auto bytes=hash.bytes();
  const auto id=encode({reinterpret_cast<const char*>(bytes.data()),bytes.size()});
  const auto metadata=base/"fixture.torrent";
  write(metadata,"d4:info"+info+'e');
  write(profile/"dlarchive"/(hash.hex()+".dat"),state);
  write(profile/"downloads.config","d9:downloadslee");
  const auto row=std::string(multi?"d14:completedbytesi13e":"d14:completedbytesi7e")+"8:save_dir"+encode(platform::pathToUtf8(data))+"9:save_file"+encode(multi?"bundle":"first.bin")+
      "5:statei70e7:torrent"+encode(platform::pathToUtf8(metadata))+"12:torrent_hash"+id+'e';
  write(profile/"dlarchive.config","d5:stubsld2:gm"+row+"4:hash"+id+"1:tl6:Scripteeee");
  const auto script=std::string(R"(plugin("simpleapi,method=setdownloadattribute&name=savepath&value=)")+
      newName+R"(;method=setdownloadattribute&name=usercomment&value=updated"))";
  write(profile/"tag.config","d1:3d1:1d1:cd7:eos.scr"+encode(script)+"5:pp.32i1ee1:n6:Script1:oleeee");
  auto lease=storage::ProfileLease::acquire(profile);
  require(lease.has_value(),"Open the archive save name profile");
  const auto tags=storage::TagManagerStartupMode::capture(*lease);
  require(tags.has_value(),"Load the save name assignment script");
  interruptAfter=nested?storage::DownloadArchiveRestoreStage::TagMovesReady:storage::DownloadArchiveRestoreStage::TagMoveCompleted;
  std::vector<storage::Error> warnings;
  const auto restored=storage::restoreArchivedDownload(*lease,hash,{},nested||checkpointed?interruptRestore:nullptr,
      &*tags,false,nullptr,&warnings);
  require(bool(restored)==!(nested||checkpointed),restored?"Restore once before the simulated interruption":restored.error().message.c_str());
  require(warnings.size()==std::size_t(collision),warnings.empty()?"Expected a destination collision":warnings.front().message.c_str());
  if (nested) {
    storage::FileOperationRequest request{hash,multi?storage::FileOperationKind::Relocate:storage::FileOperationKind::MoveFile};
    request.saveRootName=newName;
    if (multi) { request.destinationParent=data; }
    else { request.fileIndex=0;request.fileDestination=target;request.updateSingleFileSaveRoot=true; }
    auto prepared=storage::prepareFileOperation(*lease,request);
    require(prepared.has_value(),prepared?"Prepare the saved rename":prepared.error().message.c_str());
    auto confirmed=storage::confirmFileOperation(*prepared,prepared->preview().approvalScopeDigest,false);
    require(confirmed.has_value(),"Confirm the scoped save rename fixture");
    require(!storage::applyFileOperation(*lease,std::move(*prepared),*confirmed,interruptArchiveRenameAtInventory)&&
        storage::hasPendingFileOperation(*lease)&&read(target)=="payload","Interrupt after publishing the new inventory");
  }
  if (nested||checkpointed) {
    const auto recovered=storage::recoverArchiveRestore(*lease);
    require(recovered&&*recovered,recovered?"Recover the archive save name":recovered.error().message.c_str());
  }
  require(!storage::hasPendingArchiveRestore(*lease)&&!storage::hasPendingFileOperation(*lease),"Retire both save rename journals");
  require(collision||retarget?read(source)=="payload"&&read(target)==(retarget?"foreign":"occupier"):
      read(target)=="payload"&&!std::filesystem::exists(source),
      "Rename only the owned payload and preserve any conflicting file");
  if (multi) {
    require(read(linked)=="second"&&read(oldRoot/"untracked.txt")=="old extras"&&read(newRoot/"untracked.txt")=="new extras",
        "Keep external links and unrelated contents of both folders");
  }
  const auto inventory=core::Document::parse(read(profile/"downloads.config"));
  require(inventory&&inventory->find("downloads")&&inventory->find("downloads")->children.size()==1,"Read the renamed original row");
  const auto& download=inventory->find("downloads")->children.front();
  require(download.find("save_file")->bytes==platform::pathToUtf8((collision?oldRoot:newRoot).filename()),"Persist the renamed save root");
  const auto published=core::Document::parse(read(profile/"active"/(hash.hex()+".dat")));
  const auto* attributes=published?published->find("attributes"):nullptr;
  require(attributes&&attributes->find("comment")&&attributes->find("comment")->bytes=="updated","Preserve the subsequent script action");
  require(attributes->find("flags")->integer==(collision?0:8),"Suppress a subsequent automatic move of completed renamed data");
  if (multi&&!collision) {
    const auto* links=attributes->find("filelinks2");
    const auto expected="1\n"+platform::pathToUtf8(newRoot/"second.bin")+'\n'+platform::pathToUtf8(linked);
    require(links&&links->children.size()==1&&links->children.front().bytes==expected,"Rebase the original external file link");
  }
}

void verifyArchiveTagMoves(TagMoveTest test) {
  QTemporaryDir work;
  require(work.isValid(), "Create the isolated archive tag move fixture");
  const std::filesystem::path base(work.path().toStdU16String());
  const auto root = base / "profile";
  const auto source = base / "source";
  const auto first = base / "new" / "first";
  const auto blocked = base / "blocked";
  const auto ignored = base / "disabled";
  const auto last = base / "final";
  const auto foreign = base / "foreign";
  constexpr auto name = "fixture.bin";
  for (const auto& path : {root / "active", root / "dlarchive", source, blocked}) { std::filesystem::create_directories(path); }
  write(source / name, "payload");
  write(blocked / name, "existing unrelated bytes");
  const auto state = "d10:attributesd5:flagsi0e10:storetypesl1:Lee4:infod6:lengthi7e4:name11:fixture.bin"
      "12:piece lengthi16384e6:pieces20:" + std::string(20, 'p') + "ee";
  const auto document = core::Document::parse(state);
  require(document.has_value(), "Read the archive tag move identity");
  const auto hash = storage::digestOriginalTorrentIdentity(*document).value().originalKey;
  const auto digest = hash.bytes();
  const auto identifier = encode({reinterpret_cast<const char*>(digest.data()), digest.size()});
  const auto archived = root / "dlarchive" / (hash.hex() + ".dat");
  write(archived, state);
  const auto row = "d8:save_dir" + encode(platform::pathToUtf8(source)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
      + encode(platform::pathToUtf8(root / "saved.torrent")) + "12:torrent_hash" + identifier + 'e';
  write(root / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + identifier + "1:l"
      + encode(platform::pathToUtf8(source / name)) + "1:tl5:First7:Blocked8:Disabledeeee");
  write(root / "downloads.config", "d9:downloadslee");
  const auto tag = [&](int id, std::string_view title, const auto& location, bool enabled, std::string_view other = {}) {
    return encode(std::to_string(id)) + "d1:cd7:fl.init" + encode(platform::pathToUtf8(location)) + "7:pp.1024i"
        + (enabled ? "1e" : "0e") + std::string(other) + "e1:n" + encode(title) + "1:olee";
  };
  const auto cascade = "6:eos.atl" + encode(std::to_string((3LL << 32) | 4))
      + "e6:eos.otd6:gen_upi600e9:max.peersi22ee6:pp.256i1e7:pp.2048i1e";
  write(root / "tag.config", "d1:3d" + tag(1, "First", first, true, cascade) + tag(2, "Blocked", blocked, true)
      + tag(3, "Disabled", ignored, false) + tag(4, "Cascaded", last, true) + "ee");

  const bool interrupted = test != TagMoveTest::Complete;
  const bool nested = test == TagMoveTest::Relocation || test == TagMoveTest::ForeignRelocation;
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Open the archive tag move profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Load the saved tag settings");
    interruptAfter = nested ? storage::DownloadArchiveRestoreStage::TagMovesReady : storage::DownloadArchiveRestoreStage::TagMoveCompleted;
    std::vector<storage::Error> warnings;
    const auto result = storage::restoreArchivedDownload(*lease, hash, {}, interrupted ? interruptRestore : nullptr,
        &*mode, false, nullptr, &warnings);
    require(result.has_value() != interrupted, result ? "Expected an interrupted tag move" : result.error().message.c_str());
    if (!interrupted) { require(warnings.size() == 1, "Report the collision and finish the later assignment move"); }
    require(storage::hasPendingArchiveRestore(*lease) == interrupted, "Retain the unfinished tag move step");
  }
  if (interrupted) {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Reopen the archive tag move profile");
    if (nested) {
      const auto& destination = test == TagMoveTest::ForeignRelocation ? foreign : first;
      // Exercise a journal whose path spelling uses forward slashes on Windows.
      const auto target = std::filesystem::path(destination.generic_u8string());
      const auto protectedTarget = std::filesystem::path((root / "active").generic_u8string());
      const auto blockedMove = storage::prepareFileOperation(*lease, {hash, storage::FileOperationKind::Relocate, protectedTarget});
      require(!blockedMove && blockedMove.error().code == storage::ErrorCode::Conflict,
          "Reject relocation into the profile with either path separator");
      std::filesystem::create_directories(target);
      auto prepared = storage::prepareFileOperation(*lease, {hash, storage::FileOperationKind::Relocate, target});
      require(prepared.has_value(), prepared ? "Prepared tag relocation" : prepared.error().message.c_str());
      const auto approved = storage::confirmFileOperation(*prepared, prepared->preview().approvalScopeDigest, false);
      require(approved.has_value(), "Confirm the isolated relocation fixture");
      require(!storage::applyFileOperation(*lease, std::move(*prepared), *approved, interruptRelocation)
          && storage::hasPendingFileOperation(*lease), "Retain the relocation journal after destination publication");
      if (test == TagMoveTest::ForeignRelocation) {
        const auto rejected = storage::recoverArchiveRestore(*lease);
        require(!rejected && rejected.error().code == storage::ErrorCode::Conflict && std::filesystem::exists(source / name),
            "Archive recovery must refuse an unrelated relocation even for the same torrent");
        require(storage::recoverFileOperation(*lease).has_value(), "Settle the explicitly scoped test relocation");
      }
    } else {
      require(read(first / name) == "payload" && !std::filesystem::exists(source / name), "Commit the first move before interruption");
      if (test == TagMoveTest::StagedCheckpoint) {
        auto cursor = read(root / "BiglyBTC.archive-restore");
        const auto next = cursor.find("4:nexti0e");
        require(next != std::string::npos, "Find the last durable step in the tag move journal");
        cursor[next + 7] = '1';
        write(root / "BiglyBTC.archive-restore.saving", cursor);
      }
    }
    const auto recovered = storage::recoverArchiveRestore(*lease);
    require(recovered && *recovered && !storage::hasPendingArchiveRestore(*lease) && !storage::hasPendingFileOperation(*lease),
        recovered ? "Complete both journals after recovery" : recovered.error().message.c_str());
  }
  require(read(last / name) == "payload" && read(blocked / name) == "existing unrelated bytes"
      && !std::filesystem::exists(ignored) && !std::filesystem::exists(first / name) && !std::filesystem::exists(source / name)
      && !std::filesystem::exists(archived), "Move the saved data in assignment order and preserve the occupied destination");
  const auto inventory = core::Document::parse(read(root / "downloads.config"));
  require(inventory && inventory->find("downloads") && inventory->find("downloads")->children.size() == 1,
      "Publish one original library row after all tag effects");
  const auto& restored = inventory->find("downloads")->children.front();
  const auto* saveDirectory = restored.find("save_dir");
  require(saveDirectory && saveDirectory->type == core::Node::Type::Bytes
      && platform::pathFromUtf8(saveDirectory->bytes) == std::filesystem::path(last).make_preferred(),
      "Point the saved download at the final move destination");
  require(restored.find("maxul") && restored.find("maxul")->integer == 600,
      "Keep the template rates through every archive tag move");
}

enum class MetainfoMoveTest { Only, Both, InterruptedFiles, InterruptedRow, Occupied, OccupiedBackup, Missing,
    RenameCollision, RenameInterrupted, RenameCheckpointed, RenameCase };

void verifyArchiveMetainfoMove(MetainfoMoveTest test, const std::filesystem::path& external = {}) {
  QTemporaryDir work;
  require(work.isValid(), "Create the isolated metainfo move fixture");
  const std::filesystem::path base(work.path().toStdU16String());
  const auto profile = base / "profile";
  const auto data = base / "data";
  const auto metadata = profile / "torrents";
  const bool renameCase=test==MetainfoMoveTest::RenameCase;
  const bool rename=test==MetainfoMoveTest::RenameCollision||test==MetainfoMoveTest::RenameInterrupted||
      test==MetainfoMoveTest::RenameCheckpointed||renameCase;
  const auto target=rename?metadata:external.empty()?base/"destination":external/"destination";
  for (const auto& directory : {profile / "active", profile / "dlarchive", metadata, data}) {
    std::filesystem::create_directories(directory);
  }
  const auto info = "d6:lengthi7e4:name11:fixture.bin12:piece lengthi16384e6:pieces20:" + std::string(20, 'p') + 'e';
  const auto torrent = "d4:info" + info + 'e';
  const auto backup = "d7:comment6:backup4:info" + info + 'e';
  const auto state = "d10:attributesd5:flagsi0e10:storetypesl1:Lee4:info" + info + 'e';
  const auto document = core::Document::parse(state);
  require(document.has_value(), "Read the archived metainfo identity");
  const auto hash = storage::digestOriginalTorrentIdentity(*document).value().originalKey;
  const auto digest = hash.bytes();
  const auto identifier = encode({reinterpret_cast<const char*>(digest.data()), digest.size()});
  const auto old = metadata / "saved.torrent";
  const auto oldBackup = metadata / "saved.torrent.bak";
  const auto renamed=renameCase?std::filesystem::path("SAVED.torrent"):
      std::filesystem::path(test==MetainfoMoveTest::RenameCollision?u"\u0444(2).torrent":u"\u0444.torrent");
  const auto moved=target/(rename?renamed:std::filesystem::path("saved.torrent"));
  const auto movedBackup=platform::pathFromUtf8(platform::pathToUtf8(moved)+".bak");
  write(data / "fixture.bin", "payload");
  if (test != MetainfoMoveTest::Missing) { write(old, torrent); }
  write(oldBackup, backup);
  if (test == MetainfoMoveTest::Occupied || test == MetainfoMoveTest::OccupiedBackup) {
    std::filesystem::create_directories(target);
    write(test == MetainfoMoveTest::Occupied ? moved : movedBackup, torrent);
  }
  if (test==MetainfoMoveTest::RenameCollision) {
    write(metadata/std::filesystem::path(u"\u0444.torrent"),"first occupant");
    write(metadata/std::filesystem::path(u"\u0444(1).torrent"),"second occupant");
  }
  write(profile / "dlarchive" / (hash.hex() + ".dat"), state);
  const auto row = "d8:save_dir" + encode(platform::pathToUtf8(data)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
      + encode(platform::pathToUtf8(old)) + "12:torrent_hash" + identifier + 'e';
  write(profile / "dlarchive.config", "d5:stubsld2:gm" + row + "4:hash" + identifier + "1:l"
      + encode(platform::pathToUtf8(data / "fixture.bin")) + "1:tl4:Moveeeee");
  write(profile / "downloads.config", "d9:downloadslee");
  if (rename) {
    const auto script=std::string("plugin(\"simpleapi,method=setdownloadattribute&name=torrentname&value=")
        +(renameCase?"SAVED":"%D1%84")+"\")";
    write(profile/"tag.config","d1:3d1:1d1:cd7:eos.scr"+encode(script)+"5:pp.32i1ee1:n4:Move1:oleeee");
  } else {
    write(profile / "tag.config", "d1:3d1:1d1:cd7:fl.init" + encode(platform::pathToUtf8(target)) + "9:fl.init.oi"
        + (test == MetainfoMoveTest::Both ? "3e" : "2e") + "7:pp.1024i1ee1:n4:Move1:oleeee");
  }

  const bool interrupted=test==MetainfoMoveTest::InterruptedFiles||test==MetainfoMoveTest::InterruptedRow||
      test==MetainfoMoveTest::RenameInterrupted||test==MetainfoMoveTest::RenameCheckpointed;
  {
    auto lease = storage::ProfileLease::acquire(profile);
    require(lease.has_value(), "Open the archive metainfo move profile");
    const auto tags = storage::TagManagerStartupMode::capture(*lease);
    require(tags.has_value(), "Read original metainfo tag settings");
    interruptAfter=test==MetainfoMoveTest::InterruptedFiles||test==MetainfoMoveTest::RenameInterrupted?
        storage::DownloadArchiveRestoreStage::TagMetainfoPublished:
        test==MetainfoMoveTest::RenameCheckpointed?storage::DownloadArchiveRestoreStage::TagMetainfoRenameCheckpointed:
        storage::DownloadArchiveRestoreStage::TagMetainfoInventoryPublished;
    std::vector<storage::Error> warnings;
    const auto outcome = storage::restoreArchivedDownload(*lease, hash, {}, interrupted ? interruptRestore : nullptr,
        &*tags, false, nullptr, &warnings);
    require(outcome.has_value() != interrupted, outcome ? "Expected an interrupted metainfo move" : outcome.error().message.c_str());
    require(storage::hasPendingArchiveRestore(*lease) == interrupted, "Retain interrupted metainfo move state");
    const bool occupied = test == MetainfoMoveTest::Occupied || test == MetainfoMoveTest::OccupiedBackup;
    require(warnings.size() == static_cast<std::size_t>(occupied), "Report only occupied metainfo destinations");
  }
  if (interrupted) {
    auto lease = storage::ProfileLease::acquire(profile);
    require(lease.has_value() && read(moved) == torrent && read(movedBackup) == backup, "Reopen the interrupted metainfo move");
    if (test == MetainfoMoveTest::InterruptedFiles) {
      const auto saved = target / "witness";
      std::filesystem::rename(moved, saved);
      write(moved, torrent);
      const auto rejected = storage::recoverArchiveRestore(*lease);
      require(!rejected && rejected.error().code == storage::ErrorCode::Conflict && read(saved) == torrent,
          "Recovery refuses a replacement at the destination even when the bytes match");
      std::filesystem::remove(moved);
      std::filesystem::rename(saved, moved);
    }
    const auto result = storage::recoverArchiveRestore(*lease);
    require(result && *result && !storage::hasPendingArchiveRestore(*lease), result ? "Retire the metainfo move journal" : result.error().message.c_str());
  }

  const auto inventory = core::Document::parse(read(profile / "downloads.config"));
  require(inventory.has_value(), "Read the restored metainfo path in the library");
  const auto library = core::readLibrary(*inventory);
  const bool movedPrimary = test != MetainfoMoveTest::Missing && test != MetainfoMoveTest::Occupied;
  const bool movedData = test == MetainfoMoveTest::Both;
  require(library && library->downloads.size() == 1, "Publish one library row after the metainfo move");
  const auto& saved = library->downloads.front();
  require(platform::pathFromUtf8(saved.torrentFile) == std::filesystem::path(movedPrimary ? moved : old).make_preferred()
      && platform::pathFromUtf8(saved.saveDirectory) == std::filesystem::path(movedData ? target : data).make_preferred(),
      "Publish the correct torrent and payload paths");
  require(read((movedData ? target : data) / "fixture.bin") == "payload", "Preserve the torrent payload bytes");
  const auto exactName=[](const std::filesystem::path& path) {
    return std::ranges::any_of(std::filesystem::directory_iterator(path.parent_path()),[&](const auto& entry) {
      return entry.path().filename()==path.filename();
    });
  };
  if (movedPrimary) {
    require(read(moved)==torrent&&exactName(moved)&&!exactName(old),"Relocate the exact primary metainfo bytes");
  }
  if (test == MetainfoMoveTest::Occupied) { require(read(moved) == torrent && read(old) == torrent, "Leave the occupied primary and source files in place"); }
  if (movedPrimary && test != MetainfoMoveTest::OccupiedBackup) {
    require(read(movedBackup)==backup&&exactName(movedBackup)&&!exactName(oldBackup),"Relocate the exact companion backup bytes");
  } else { require(read(oldBackup) == backup, "Preserve the original backup when it cannot move"); }
  if (test == MetainfoMoveTest::OccupiedBackup) { require(read(movedBackup) == torrent, "Keep the occupied backup untouched"); }
  if (test == MetainfoMoveTest::Missing) { require(!std::filesystem::exists(target), "A missing .torrent does not create a move destination"); }
  if (test==MetainfoMoveTest::RenameCollision) {
    require(read(metadata/std::filesystem::path(u"\u0444.torrent"))=="first occupant"&&
        read(metadata/std::filesystem::path(u"\u0444(1).torrent"))=="second occupant","Keep both occupied torrent names intact");
  }
}

void verifyArchiveOptionTemplates(std::optional<storage::DownloadArchiveRestoreStage> interruption, bool gzip) {
  QTemporaryDir work;
  require(work.isValid(), "Create an isolated options-template restore profile");
  const std::filesystem::path root(work.path().toStdU16String());
  const auto wire = QByteArray::fromBase64(
      "H4sIAAAAAAAC/22OWRLCQAhEy5vkBFYmm8ptiHQiZTIZZ7FyfHH5lK/m0TSIq4lzjjqWjCQ9TQvPSWsYDxx5RUZMcqGV92OA"
      "aW0x0Bb4UdDTHTCIjtRPmwy0wM/5picj3nado0n3XCKOo3rXUFBcUf1cbmjPnYV9YGrs4J+yeUQqK6Qj4cximV9QvVtH"
      "h56evKios0fwAiuxBAzQAAAA").toStdString();
  const auto before = storage::EncodedDocument::parse(wire);
  require(before && before->compressed(), "Read the original gzip archive fixture");
  const auto hash = storage::digestOriginalTorrentIdentity(before->document()).value().originalKey;
  const auto digest = hash.bytes();
  const auto identifier = encode({reinterpret_cast<const char*>(digest.data()), digest.size()});
  const auto archived = root / "dlarchive" / (hash.hex() + ".dat");
  const auto active = root / "active" / (hash.hex() + ".dat");
  const auto source = gzip ? wire : before->document().originalBytes();
  std::filesystem::create_directory(archived.parent_path());
  std::filesystem::create_directory(active.parent_path());
  write(archived, source);
  write(root / "fixture.bin", "payload");
  write(root / "downloads.config", "d9:downloadslee");
  const auto row = "d5:maxdli100e5:maxuli200e8:save_dir" + encode(platform::pathToUtf8(root))
      + "9:save_file11:fixture.bin5:statei70e7:torrent" + encode(platform::pathToUtf8(root / "saved.torrent"))
      + "12:torrent_hash" + identifier + 'e';
  const auto catalog = "d5:stubsld2:gm" + row + "4:hash" + identifier + "1:l" + encode(platform::pathToUtf8(root / "fixture.bin"))
      + "1:tl5:First6:Second8:Disabledeeee";
  write(root / "dlarchive.config", catalog);

  const auto tag = [](int id, std::string_view name, std::string_view configuration) {
    return encode(std::to_string(id)) + "d1:c" + std::string(configuration) + "1:n" + encode(name) + "1:olee";
  };
  const auto tags = "d1:3d" + tag(1, "First", "d6:eos.atl" + encode(std::to_string((3LL << 32) | 4))
      + "e6:eos.otd8:gen_downi1000e6:gen_upi5500e9:max.peersi17ee6:pp.256i1e7:pp.2048i1ee")
      + tag(2, "Second", "d6:eos.otd8:gen_downi2222e9:max.peersi19e11:max.uploadsi6ee6:pp.256i1ee")
      + tag(3, "Disabled", "d6:eos.otd6:gen_upi1ee6:pp.256i0ee")
      + tag(4, "Cascaded", "d6:eos.otd6:futurei72e6:gen_upi6700e9:max.peersi23e30:max.peers.when.seeding.enabledi1ee6:pp.256i1ee") + "ee";
  write(root / "tag.config", tags);
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Own the original options-template restore profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode.has_value(), "Read the saved tag manager mode");
    if (interruption) { interruptAfter = *interruption; }
    const auto result = storage::restoreArchivedDownload(*lease, hash, {}, interruption ? interruptRestore : nullptr, &*mode);
    require(result.has_value() != interruption.has_value(), result ? "Expected an interrupted options restore" : result.error().message.c_str());
    require(storage::hasPendingArchiveRestore(*lease) == interruption.has_value(), "Find the original archive intent after interruption");
  }
  if (interruption) {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Reacquire the options-template profile");
    require(read(archived) == source, "Keep the exact archived state until the restore commits");
    auto conflict = source;
    conflict.back() ^= 1;
    write(archived, conflict);
    const auto denied = storage::recoverArchiveRestore(*lease);
    require(!denied && denied.error().code == storage::ErrorCode::Conflict && read(archived) == conflict,
        "The archive state preimage must match even after interruption");
    write(archived, source);
    const auto restored = storage::recoverArchiveRestore(*lease);
    require(restored && *restored, restored ? "No options restore was recovered" : restored.error().message.c_str());
  }
  const auto inventory = core::Document::parse(read(root / "downloads.config"));
  require(inventory && inventory->find("downloads") && inventory->find("downloads")->children.size() == 1,
      "Publish exactly one row with the template rates");
  const auto& restored = inventory->find("downloads")->children.front();
  require(restored.find("maxul") && restored.find("maxul")->integer == 6700
      && restored.find("maxdl") && restored.find("maxdl")->integer == 2222, "Apply only enabled templates in dispatcher order");
  const auto after = storage::EncodedDocument::parse(read(active));
  require(after && after->compressed() == gzip, "Keep the original archive state encoding");
  const auto& body = after->document();
  const auto* attributes = body.find("attributes");
  const auto* parameters = attributes ? attributes->find("parameters") : nullptr;
  require(parameters && parameters->find("max.peers") && parameters->find("max.peers")->integer == 23
      && parameters->find("max.uploads") && parameters->find("max.uploads")->integer == 6
      && parameters->find("max.peers.when.seeding.enabled") && parameters->find("max.peers.when.seeding.enabled")->integer == 1
      && parameters->find("opaque") && parameters->find("opaque")->bytes == "keepe" && !parameters->find("future"),
      "Apply known parameters in the same cascade and retain unrelated settings");
  require(body.find("resume") && before->document().find("resume") && storage::digestOriginalTorrentIdentity(body).value().originalKey == hash
      && core::encodeValue(*body.find("resume")).value() == core::encodeValue(*before->document().find("resume")).value()
      && !std::filesystem::exists(archived) && read(root / "fixture.bin") == "payload",
      "Preserve the torrent identity, resume data, and payload through options restore");
  const auto restoredTags = core::readSavedDownloadTags(read(root / "tag.config"));
  require(restoredTags && restoredTags->tags.size() == 4 && std::ranges::all_of(restoredTags->tags, [&](const auto& tag) {
    return tag.uniqueHashes == std::vector<core::TorrentHash>{hash};
  }), "Restore all manual memberships including the cascade and disabled template tag");
}

void verifyRestore(std::optional<storage::DownloadArchiveRestoreStage> interrupt, bool existingMarker = false,
    bool deleteMetainfo = false, bool externalMetainfo = false, MovedMetainfo moved = MovedMetainfo::None,
    ArchiveLifecycle actions = ArchiveLifecycle::None, ArchiveMembership membership = ArchiveMembership::None) {
  const bool membershipActions = membership != ArchiveMembership::None;
  const bool mixed = membershipActions && membership != ArchiveMembership::Assign;
  const bool paused = membership == ArchiveMembership::Pause;
  const bool forced = actions == ArchiveLifecycle::ForceLast || membership == ArchiveMembership::Resume;
  const bool queued = actions == ArchiveLifecycle::Queue || membership == ArchiveMembership::Queue;
  const bool starts = actions != ArchiveLifecycle::None || forced || queued;
  QTemporaryDir work;
  std::optional<QTemporaryDir> external;
  std::optional<std::filesystem::path> externalMetadata;
  if (externalMetainfo) {
    external.emplace();
    require(external->isValid(),"Create an independent saved metainfo directory");
    externalMetadata.emplace(external->path().toStdU16String());
  }
  require(work.isValid(), "Create the isolated restore profile");
  const std::filesystem::path root(work.path().toStdU16String());
  std::filesystem::create_directories(root / "dlarchive");
  std::filesystem::create_directories(root / "active");
  const auto state = "d10:attributesd5:flagsi0e10:storetypesl1:Lee4:infod6:lengthi7e4:name11:fixture.bin"
      "12:piece lengthi16384e6:pieces20:" + std::string(20, 'p') + "e6:resumed4:datad11:resume data1:\x01" "5:validi1eeee";
  const auto document = core::Document::parse(state);
  require(document.has_value(), "Parse test torrent state");
  const auto identity = storage::digestOriginalTorrentIdentity(*document);
  require(identity.has_value(), "Derive the original test torrent identity");
  const auto hash = identity->originalKey;
  const auto hashBytes = hash.bytes();
  const std::string_view rawHash(reinterpret_cast<const char*>(hashBytes.data()), hashBytes.size());
  const auto archived = root / "dlarchive";
  const auto active = root / "active";
  const auto stateName = hash.hex() + ".dat";
  const auto nested = std::filesystem::path(hash.hex()) / "auxiliary";
  std::filesystem::create_directories(archived / nested);
  write(archived / stateName, state);
  write(archived / nested / "kept.bin", "auxiliary bytes");
  auto metadataRoot=root;
#ifndef _WIN32
  if (deleteMetainfo&&!externalMetainfo) {
    metadataRoot=root/"alias";
    std::filesystem::create_directory_symlink(root,metadataRoot);
  }
#endif
  const auto directory=externalMetadata.value_or(metadataRoot/"torrents");
  const auto metadata=platform::pathToUtf8(directory/"original.torrent");
  const auto target = platform::pathToUtf8(root / "fixture.bin");
  const std::string supplementaryTag = "\U00010400";
  const std::string privateUseTag = "\uE000";
  const auto actionTags = actions == ArchiveLifecycle::ClearLast ? "5:Force5:Clear" :
      actions == ArchiveLifecycle::ForceLast ? "5:Clear5:Force" : actions == ArchiveLifecycle::Queue ? "5:Queue" : "";
  const auto stub = "d2:gmd8:save_dir" + encode(platform::pathToUtf8(root)) + "9:save_file11:fixture.bin5:statei70e7:torrent"
      + encode(metadata) + "12:torrent_hash" + encode(rawHash) + "e4:hash" + encode(rawHash) + "1:l" + encode(target)
      + "1:tl4:Auto4:Kept5:Saved" + encode(supplementaryTag) + encode(privateUseTag) + encode(supplementaryTag) + actionTags
      + (membershipActions ? "10:On restore6:Second6:Victim" : "") + "ee";
  const auto catalog = "d4:note4:kept5:stubsl" + stub + "ee";
  write(root / storage::DownloadArchiveFile, catalog);
  const std::string existingPause = "d4:hash20:" + std::string(20, 'q') + "5:forcei1e5:owneri2e6:opaque1:xe";
  write(root / "downloads.config", mixed ? "d9:downloadsle10:pause_datal" + existingPause + "ee" : "d9:downloadslee");
  write(root / "fixture.bin", "payload");
  const auto useRussian = existingMarker || interrupt == storage::DownloadArchiveRestoreStage::TagsPublished;
  const std::string markerName = useRussian ? "Восстановлено" : "Restored";
  if (useRussian) { write(root / "biglybt.config", "d6:locale5:ru_RUe"); }
  const auto movedDirectory = root / "new torrents";
  if (moved != MovedMetainfo::None) {
    std::filesystem::create_directory(movedDirectory);
    write(root / "biglybt.config", "d33:General_sDefaultTorrent_Directory" + encode(platform::pathToUtf8(movedDirectory)) + 'e');
    write(movedDirectory / "original.torrent", moved == MovedMetainfo::Foreign
        ? std::string(state).replace(state.find("fixture.bin"), 11, "foreign.bin") : state);
    if (moved == MovedMetainfo::OriginalStillPresent) {
      std::filesystem::create_directory(directory);
      write(directory / "original.torrent", state);
    }
  }
  const std::string markerRecord = existingMarker ? "1:3d1:cd3:pubi1ee1:n" + encode(markerName) + "1:olee" : "";
  const std::string actionRecords = actions == ArchiveLifecycle::None ? "" :
      "1:4d1:cd4:pp.8i1ee1:n5:Force1:olee1:5d1:cd5:pp.16i1ee1:n5:Clear1:olee1:6d1:cd4:pp.2i1ee1:n5:Queue1:olee";
  std::string membershipRecords;
  if (membershipActions) {
    const auto tag = [&](int id, std::string_view name, std::string_view settings = {}) {
      membershipRecords += encode(std::to_string(id)) + "d1:cd" + std::string(settings) + "e1:n" + encode(name) + "1:olee";
    };
    const auto uids = [](std::initializer_list<int> ids) {
      std::string list = "l";
      for (const auto id : ids) { list += encode(std::to_string((3LL << 32) | id)); }
      return list + 'e';
    };
    tag(10, "On restore", "6:eos.at" + uids({11, 12, 9999}) + "6:eos.rt" + uids({12, 13})
        + (mixed ? "4:pp.8i1e" : "") + "7:pp.2048i1e8:pp.16384i1e");
    tag(11, "Stage", "6:eos.at" + (mixed ? uids({10, 12, 14, 17}) : uids({10, 12, 14}))
        + "6:eos.rt" + uids({13}) + "7:pp.2048i1e8:pp.16384i1e");
    tag(12, "Transient");
    tag(13, "Victim");
    tag(14, "Final", "6:eos.at" + uids({16}) + "7:pp.2048i0e");
    tag(15, "Second", "6:eos.at" + uids({13}) + "7:pp.2048i1e");
    tag(16, "Disabled target");
    if (mixed) {
      std::string lifecycle;
      switch (membership) {
        case ArchiveMembership::Pause: lifecycle = "5:pp.64i1e"; break;
        case ArchiveMembership::Resume: lifecycle = "6:eos.at" + uids({18}) + "5:pp.64i1e7:pp.2048i1e"; break;
        case ArchiveMembership::Stop: lifecycle = "4:pp.4i1e"; break;
        case ArchiveMembership::Queue: lifecycle = "8:pp.32768i1e"; break;
        default: break;
      }
      tag(17, "Lifecycle", lifecycle);
      if (membership == ArchiveMembership::Resume) { tag(18, "Resume", "6:pp.128i1e"); }
    }
  }
  write(root / "tag.config", "d1:3d1:1d1:cd11:pp.untaggedi1ee1:n4:Auto1:olee"
      "1:2d1:cd6:b.downl4:2048e4:b.upl2:17e6:rl.alsi0e9:rl.maxadli2e9:rl.maxacdi1ee1:n4:Kept1:olee" + markerRecord + actionRecords + membershipRecords + "ee");
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Acquire isolated original restore profile");
    const auto mode = storage::TagManagerStartupMode::capture(*lease);
    require(mode && mode->enabled(), "Capture original tag manager startup mode");
    require(storage::archiveRestoredTagName(*mode) == markerName, "Read the same localized marker for archive and restore");
    if (interrupt) { interruptAfter = *interrupt; }
    std::optional<storage::ArchiveLifecycleStart> start;
    const auto result = storage::restoreArchivedDownload(*lease, hash, {}, interrupt ? interruptRestore : nullptr,
        &*mode, true, actions != ArchiveLifecycle::None || mixed ? &start : nullptr);
    require(result.has_value() != interrupt.has_value(), result ? "Interruption was not observed" : result.error().message.c_str());
    require(storage::hasPendingArchiveRestore(*lease) == interrupt.has_value(), "Detect the actual restore journal");
    require(interrupt || !starts ? !start : start && start->forceStart == forced && start->queued == queued,
        "Return only the final committed start intent to the normal worker");
  }
  if (interrupt) {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Reopen the interrupted original profile");
    const auto result = storage::recoverArchiveRestore(*lease);
    require(result && *result, result ? "No restore journal was recovered" : result.error().message.c_str());
    require(!storage::hasPendingArchiveRestore(*lease), "Retire the recovered restore journal");
  }
  const auto inventory = core::Document::parse(read(root / "downloads.config"));
  require(inventory.has_value(), "Reparse the restored Java library inventory");
  const auto saved = core::readLibrary(*inventory);
  const auto expectedStartup = queued ? core::StartupState::Queued :
      starts ? core::StartupState::Waiting : core::StartupState::Stopped;
  require(saved && saved->downloads.size() == 1 && saved->downloads.front().hash == hash
      && saved->downloads.front().startup == expectedStartup
      && saved->downloads.front().forceStart == forced, "Restore one original row and ordered lifecycle intent");
  const auto expectedPauses = static_cast<std::size_t>(mixed) + static_cast<std::size_t>(paused);
  require(saved->paused.size() == expectedPauses, "Restore precisely the final pause entries");
  if (mixed) {
    require(inventory->originalBytes().contains(existingPause), "Preserve the existing unrelated pause bytes");
  }
  if (paused) {
    const auto& pause = saved->paused.back();
    require(pause.hash == hash && pause.forceStart && pause.owner == 1, "Restore the original force state on subsequent resume");
  }
  const auto expectedMetainfo = moved == MovedMetainfo::Valid
      ? platform::pathToUtf8(std::filesystem::canonical(movedDirectory) / "original.torrent") : metadata;
  require(saved->downloads.front().torrentFile == expectedMetainfo,
      "Restore a verified moved metainfo path and preserve existing or unmatched paths");
  require(read(root / storage::DownloadArchiveFile) == "d4:note4:kept5:stubslee",
      "Remove only the archived row and preserve other catalog fields");
  require(read(active / stateName) == state && read(active / nested / "kept.bin") == "auxiliary bytes"
      && std::filesystem::is_empty(archived) && read(root / "fixture.bin") == "payload",
      "Restore exact state while leaving payload content intact");
  const auto savedTags = core::readSavedDownloadTags(read(root / "tag.config"));
  if (actions != ArchiveLifecycle::None) {
    require(savedTags && savedTags->tags.size() == 9, "Recover the action tag memberships with the library row");
    for (const auto& tag : savedTags->tags) {
      if (tag.rawName == "Force" || tag.rawName == "Clear" || tag.rawName == "Queue") {
        const bool expected = (tag.rawName == "Queue") == (actions == ArchiveLifecycle::Queue);
        require(expected ? tag.uniqueHashes == std::vector<core::TorrentHash>{hash} : tag.uniqueHashes.empty(),
            "Restore only action tags present in this archive entry");
      }
    }
    return;
  }
  if (membershipActions) {
    const std::size_t expectedTags = 13 + static_cast<std::size_t>(mixed)
        + static_cast<std::size_t>(membership == ArchiveMembership::Resume);
    require(savedTags && savedTags->tags.size() == expectedTags, "Recover original definitions and cascaded memberships");
    for (const auto& tag : savedTags->tags) {
      const bool member = tag.rawName != "Victim" && tag.rawName != "Disabled target" && tag.rawName != "Auto";
      require(member ? tag.uniqueHashes == std::vector<core::TorrentHash>{hash} : tag.uniqueHashes.empty(),
          "Replay explicit assign and remove actions in original FIFO order");
    }
    return;
  }
  require(savedTags && savedTags->tags.size() == 6 && std::ranges::all_of(savedTags->tags, [&](const auto& tag) {
    return tag.rawName == "Auto" ? tag.uniqueHashes.empty() : tag.uniqueHashes == std::vector<core::TorrentHash>{hash};
  }), "Restore ordinary manual tags and leave automatic memberships to their owner");
  const auto created = std::ranges::find_if(savedTags->tags, [](const auto& tag) { return tag.rawName == "Saved"; });
  require(created != savedTags->tags.end(), "Recreate the archived tag missing from the current profile");
  const auto supplementary = std::ranges::find_if(savedTags->tags, [&](const auto& tag) { return tag.rawName == supplementaryTag; });
  const auto privateUse = std::ranges::find_if(savedTags->tags, [&](const auto& tag) { return tag.rawName == privateUseTag; });
  require(supplementary != savedTags->tags.end() && privateUse != savedTags->tags.end()
      && supplementary->id && privateUse->id && supplementary->id < privateUse->id,
      "Restore manual tags once in serialized Java order, including supplementary Unicode characters");
  const auto* createdRecord = savedTags->source->find("3")->find(created->idKey);
  const auto* createdSettings = createdRecord ? createdRecord->find("c") : nullptr;
  require(createdRecord && (!createdSettings || (!createdSettings->find("gr") && !createdSettings->find("pub"))),
      "A recreated archive tag retains the ordinary grouping and public defaults");
  const auto marker = std::ranges::find_if(savedTags->tags, [&](const auto& tag) { return tag.rawName == markerName; });
  require(marker != savedTags->tags.end(), "Restore adds the original localized marker once");
  const auto* markerSettings = savedTags->source->find("3")->find(marker->idKey)->find("c");
  const auto* publicTag = markerSettings ? markerSettings->find("pub") : nullptr;
  require(publicTag && publicTag->type == core::Node::Type::Integer && publicTag->integer == (existingMarker ? 1 : 0),
      "New marker is private and the existing marker retains its public preference");
  const auto* totals = savedTags->source->find("3")->find("2")->find("c")->find("b.up");
  require(totals && totals->children.front().bytes == "17", "Preserve original tag transfer statistics");
  const auto queueRules=core::savedTagQueueRules(*savedTags);
  const auto queueTag=queueRules.find(hash.hex());
  require(queueTag!=queueRules.end()&&queueTag->second.activityLimits.size()==1,
      "Restoration returns the download to its configured queue cohort");
  const auto& limit=queueTag->second.activityLimits.front();
  require(limit.id==2&&limit.maximumDownloads==2&&limit.maximumSeeds==1&&!limit.strict,
      "Preserve the active download, seed, and strictness settings when restoring a tagged item");

  const std::array<std::string, 5> manualTags{privateUseTag, "Saved", supplementaryTag, "Kept", "Saved"};
  const bool interruptArchive = interrupt && *interrupt != storage::DownloadArchiveRestoreStage::TagsPublished;
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Hold the original restored profile for archiving");
    const auto result = storage::archiveStoppedDownload(*lease, hash, 1700000000000, manualTags, {},
        interruptArchive ? interruptRestore : nullptr);
    require(result.has_value() != interruptArchive, result ? "Interruption was not observed" : result.error().message.c_str());
  }
  {
    auto lease = storage::ProfileLease::acquire(root);
    require(lease.has_value(), "Reopen the archived original profile");
    if (interruptArchive) {
      const auto result = storage::recoverArchiveRestore(*lease);
      require(result && *result, result ? "No archive journal was recovered" : result.error().message.c_str());
    }
    const auto catalogAfter = storage::readDownloadArchive(*lease);
    require(catalogAfter && catalogAfter->stubs.size() == 1 && catalogAfter->stubs.front().hash == hash
        && catalogAfter->stubs.front().metadata.tags == std::vector<std::string>{"Kept", "Saved", supplementaryTag, privateUseTag},
        "Archive the original identity and manual tag names sorted by Java UTF-16 order");
    require(!storage::hasPendingArchiveRestore(*lease) && !std::filesystem::exists(active / stateName)
        && read(archived / stateName) == state && read(archived / nested / "kept.bin") == "auxiliary bytes"
        && read(root / "fixture.bin") == "payload", "Archive verified state and auxiliary bytes while preserving payload files");
  }
  if (!interrupt || *interrupt == storage::DownloadArchiveRestoreStage::JournalSynced
      || *interrupt == storage::DownloadArchiveRestoreStage::CatalogPublished) {
    verifyDiscard(root, hash, interrupt, deleteMetainfo, externalMetadata);
  }
}
} // namespace

int main(int argc, char** argv) try {
  if (argc==2&&std::string_view(argv[1])=="--case-rename") {
    QCoreApplication application(argc,argv);
    for (const auto test:{ArchivePathTest::SingleCase,ArchivePathTest::MultiCase,ArchivePathTest::InterruptedCase}) {
      verifyArchiveFilePath(test);
    }
    std::cout << "Archive case-only names and interrupted restoration passed\n";
    return 0;
  }
  QApplication application(argc, argv);
  if (argc != 2) { return 2; }
  const auto fixture = read(argv[1]);
  QTemporaryDir work;
  require(work.isValid(), "Create the isolated archive profile");
  const std::filesystem::path root(work.path().toStdU16String());
  const auto primary = root / storage::DownloadArchiveFile;
  auto lease = storage::ProfileLease::acquire(root);
  require(lease.has_value(), "Hold the archive fixture profile");

  const auto missing = storage::readDownloadArchive(*lease);
  require(missing && !missing->source && missing->stubs.empty(), "A profile with no archive has no entries");
  write(primary, fixture);
  auto archive = storage::readDownloadArchive(*lease);
  require(archive && archive->source && archive->stubs.size() == 2, "Load both actual Java rows");
  require(archive->source->document().find("other") && read(primary) == fixture, "Preserve raw archive bytes");
  const auto& first = archive->stubs[0];
  const auto& second = archive->stubs[1];
  require(first.hash && first.hash->bytes().size() == 20 && second.hash && second.hash->bytes().size() == 32,
      "Preserve the original v1 then v2 catalog order");
  require(first.metadata.category == "Linux" && first.metadata.files == 2
      && first.metadata.fileLengths == std::vector<std::int64_t>{-1024, 4096}
      && first.metadata.shareRatio == 1245 && first.metadata.tags == std::vector<std::string>{"Kept", "Saved"},
      "Retain Original archive fields and incomplete-file sign");
  require(first.metadata.fileEntries.size()==2&&first.metadata.fileEntries[0].relative
      &&first.metadata.fileEntries[0].path=="part.iso"&&first.metadata.fileEntries[0].length==-1024
      &&!first.metadata.fileEntries[1].relative&&first.metadata.fileEntries[1].path=="/nonexistent/linked file",
      "Distinguish relative and linked archived files in their original order");
  require(first.metadata.size == 5120 && first.metadata.completedMillis == 1699999000000
      && second.metadata.completedMillis == 0, "Match Original display values");

  auto packet = std::make_shared<ui::DownloadArchivePacket>();
  packet->session = 17;
  packet->writable = true;
  auto earlier = first;
  const auto firstHash = QString::fromStdString(first.hash->hex());
  const auto secondWritable = core::TorrentHash::parse("abcdefghijklmnopqrst");
  require(secondWritable.has_value(), "Use a second writable identity for the selection test");
  earlier.hash = *secondWritable;
  const auto earlierHash = QString::fromStdString(earlier.hash->hex());
  earlier.metadata.archivedMillis = 1;
  const auto savedFolder = root / "Saved files";
  const auto fallbackFolder = root / std::filesystem::path(u"Archive \u03a9");
  std::filesystem::create_directories(savedFolder);
  std::filesystem::create_directories(fallbackFolder);
  write(savedFolder / "payload.bin", "fixture data");
  earlier.metadata.savePath = platform::pathToUtf8(fallbackFolder / "missing" / "file.bin");
  packet->rows = std::move(archive->stubs);
  packet->rows[0].metadata.savePath = platform::pathToUtf8(savedFolder / "payload.bin");
  packet->rows[1].metadata.savePath = "relative/example";
  packet->rows.push_back(std::move(earlier));
  packet->rowRevisions.insert(firstHash, QStringLiteral("first"));
  packet->rowRevisions.insert(earlierHash, QStringLiteral("earlier"));
  auto parentPacket = std::make_shared<ui::DownloadArchivePacket>(*packet);
  parentPacket->openContainingFolder = true;
  parentPacket->showFullFilePaths = true;
  parentPacket->removeMetainfoByDefault = true;
  parentPacket->rows[0].metadata.savePath = platform::pathToUtf8(savedFolder);
  parentPacket->rows[0].metadata.fileEntries[0].path = "payload.bin";
  ui::DownloadArchiveDialog dialog(std::move(packet));
  auto* table = dialog.findChild<QTableView*>("archived-downloads-table");
  require(table && table->model()->rowCount() == 3, "Show all archive rows");
  auto* model = table->model();
  require(model->index(0, 0).data().toString() == "Original v2" && model->index(0, 3).data().toString().isEmpty()
      && model->index(1, 0).data().toString() == QStringLiteral("Open source Ω"),
      "Display preserved text, newest first, with no fabricated completion date");
  auto* restore = dialog.findChild<QPushButton*>("restore-archived-download");
  auto* restoreAndStart = dialog.findChild<QPushButton*>("restore-and-start-archived-downloads");
  auto* remove = dialog.findChild<QPushButton*>("remove-archived-downloads");
  auto* removeData=dialog.findChild<QPushButton*>("remove-archived-downloads-with-data");
  require(removeData&&!removeData->isEnabled(),"Data removal requires an archive selection");
  auto* openFolder = dialog.findChild<QPushButton*>("open-archived-folders");
  require(restore && restoreAndStart && remove && !restore->isEnabled() && !restoreAndStart->isEnabled() && !remove->isEnabled(),
      "Archive actions require a selection");
  require(openFolder && !openFolder->isEnabled(), "Opening a folder requires a selected native save location");
  table->selectRow(0);
  require(!restore->isEnabled() && !restoreAndStart->isEnabled() && !remove->isEnabled(),
      "Full v2 display identity cannot issue an original archive action");
  require(!openFolder->isEnabled(), "A relative archive save location cannot be opened");
  table->selectRow(1);
  require(restore->isEnabled() && restoreAndStart->isEnabled() && remove->isEnabled(),
      "Archive actions enable for a selected original identity");
  quint64 requestedSession = 0;
  QStringList requestedHashes;
  bool requestedStart = false;
  QObject::connect(&dialog, &ui::DownloadArchiveDialog::restoreRequested, &dialog, [&](quint64 session, QStringList hashes, bool start) {
    requestedSession = session;
    requestedHashes = std::move(hashes);
    requestedStart = start;
  });
  restore->click();
  require(requestedSession == 17 && requestedHashes == QStringList{firstHash} && !requestedStart,
      "Sortable archive selection routes the original identity and live profile session");
  auto* selection = table->selectionModel();
  selection->select(model->index(2, 0), QItemSelectionModel::Select | QItemSelectionModel::Rows);
  QStringList shownLocations;
  bool showSelectedItem = false;
  QObject::connect(&dialog, &ui::DownloadArchiveDialog::openLocationsRequested, &dialog,
      [&](QStringList locations, bool reveal) { shownLocations = std::move(locations); showSelectedItem = reveal; });
  openFolder->click();
  const auto nativeFolder = [](const auto& path) {
    return QDir::fromNativeSeparators(QString::fromStdString(platform::pathToUtf8(path)));
  };
  require(showSelectedItem && shownLocations.size() == 2 && shownLocations.contains(nativeFolder(savedFolder / "payload.bin"))
      && shownLocations.contains(nativeFolder(fallbackFolder)), "Show the exact archived file and the nearest existing ancestor");
  ui::DownloadArchiveDialog parentDialog(std::move(parentPacket));
  auto* parentTable = parentDialog.findChild<QTableView*>("archived-downloads-table");
  auto* openParent = parentDialog.findChild<QPushButton*>("open-archived-folders");
  require(parentTable && openParent && openParent->text() == QStringLiteral("Open Containing Folder"),
      "Show the original containing folder action when enabled");
  QStringList openedParents;
  bool revealParent = true;
  QObject::connect(&parentDialog, &ui::DownloadArchiveDialog::openLocationsRequested, &parentDialog,
      [&](QStringList locations, bool reveal) { openedParents = std::move(locations); revealParent = reveal; });
  parentTable->selectRow(1);
  openParent->click();
  require(!revealParent && openedParents == QStringList{nativeFolder(savedFolder.parent_path())},
      "Containing folder for a saved directory opens its parent");
  auto* parentFiles=parentDialog.findChild<QTableView*>("archived-files-table");
  require(parentFiles&&parentFiles->model()->rowCount()==2,"Show files for the selected archive row");
  auto* fileModel=parentFiles->model();
  const auto fullName=QDir::toNativeSeparators(nativeFolder(savedFolder/"payload.bin"));
  int fileIndex=-1;
  for (int row=0;row<fileModel->rowCount();++row) {
    if (fileModel->index(row,0).data().toString()==fullName) { fileIndex=row; }
  }
  require(fileIndex>=0&&fileModel->index(fileIndex,1).data().toString().startsWith('(')
      &&fileModel->index(fileIndex,1).data(Qt::UserRole).toLongLong()==-1024,
      "Show the absolute path and the original incomplete size sign");
  parentFiles->selectRow(fileIndex);
  require(parentFiles->actions().size()==1&&parentFiles->actions().front()->isEnabled(),"Reveal a selected archived file");
  parentFiles->actions().front()->trigger();
  require(!revealParent&&openedParents==QStringList{nativeFolder(savedFolder)},"Open the selected archived file's containing folder");
  auto* removeFromParent=parentDialog.findChild<QPushButton*>("remove-archived-downloads");
  require(removeFromParent&&removeFromParent->isEnabled(),"A saved torrent can be removed from the archive");
  bool configuredDefault=false, removedFromParent=false;
  QObject::connect(&parentDialog,&ui::DownloadArchiveDialog::removeRequested,&parentDialog,
      [&](quint64,QStringList,bool){removedFromParent=true;});
  QTimer::singleShot(0,&parentDialog,[&] {
    const auto questions=parentDialog.findChildren<QMessageBox*>();
    for(auto* question:questions){
      if(!question->isVisible()){continue;}
      configuredDefault=question->checkBox()&&question->checkBox()->isChecked();
      question->reject();break;
    }
  });
  removeFromParent->click();
  require(configuredDefault&&!removedFromParent,"Show the configured metainfo preference in the confirmation");
  restoreAndStart->click();
  require(requestedSession == 17 && requestedHashes.size() == 2 && requestedHashes.contains(firstHash)
      && requestedHashes.contains(earlierHash) && requestedStart, "Restore and Start routes both selected original identities");
  QStringList removedHashes;
  bool removedMetainfo=false,removedPayload=false;
  ui::ArchiveRowRevisions confirmedRows;
  QObject::connect(&dialog, &ui::DownloadArchiveDialog::removeRequested, &dialog,
      [&](quint64 session,QStringList hashes,bool metainfo,bool data,ui::ArchiveRowRevisions revisions) {
    confirmedRows = std::move(revisions);
    removedPayload=data;
    requestedSession = session;
    removedHashes = std::move(hashes);
    removedMetainfo=metainfo;
  });
  const auto respondToRemoval = [&](QMessageBox::StandardButton answer, bool metainfo=false) {
    QTimer::singleShot(0, &dialog, [&dialog, answer, metainfo] {
      for (auto* question:dialog.findChildren<QMessageBox*>()) {
        if (!question->isVisible()) { continue; }
        if (metainfo&&question->checkBox()) { question->checkBox()->setChecked(true); }
        if (auto* choice = question->button(answer)) { choice->click(); }
        else { question->reject(); }
        break;
      }
    });
    remove->click();
  };
  respondToRemoval(QMessageBox::Cancel);
  require(removedHashes.isEmpty(), "Cancelling removal preserves the selection");
  respondToRemoval(QMessageBox::Yes);
  require(requestedSession == 17 && removedHashes.size() == 2 && removedHashes.contains(firstHash)
      && removedHashes.contains(earlierHash)&&!removedMetainfo,"Confirmed removal forwards both selected archive identities");
  respondToRemoval(QMessageBox::Yes,true);
  require(removedMetainfo&&!removedPayload,"Removing archive metadata preserves downloaded data");
  QTimer::singleShot(0,&dialog,[&] {
    for(auto* question:dialog.findChildren<QMessageBox*>()){
      if(question->isVisible()){question->button(QMessageBox::Yes)->click();break;}
    }
  });
  require(removeData->isEnabled(),"An ordinary archive selection can request data removal");
  removeData->click();
  require(removedPayload && confirmedRows.size() == 2 && confirmedRows.value(firstHash) == "first"
      && confirmedRows.value(earlierHash) == "earlier", "Explicit data removal forwards the two confirmed entries");
  selection->select(model->index(0, 0), QItemSelectionModel::Select | QItemSelectionModel::Rows);
  require(!restore->isEnabled() && !restoreAndStart->isEnabled() && !remove->isEnabled(),
      "A mixed supported and unsupported selection cannot issue a partial command");

  const auto backup = root / "dlarchive.config.bak";
  write(backup, fixture);
  write(primary, "unreadable original bytes");
  const auto recovered = storage::readDownloadArchive(*lease);
  require(recovered && recovered->source && recovered->source->recoverySource() == storage::RecoverySource::Backup
      && recovered->stubs.size() == 2, "Read the recoverable archive candidate");
  require(read(primary) == "unreadable original bytes" && read(backup) == fixture,
      "Inspecting a recovery copy preserves both candidates");
  std::filesystem::remove(primary);
  write(backup, "incomplete archive backup");
  const auto incomplete = storage::readDownloadArchive(*lease);
  require(!incomplete && incomplete.error().code == storage::ErrorCode::InvalidFormat
      && read(backup) == "incomplete archive backup", "Report an incomplete archive without clearing it");

  std::stop_source cancelled;
  cancelled.request_stop();
  const auto stopped = storage::readDownloadArchive(*lease, cancelled.get_token());
  require(!stopped && stopped.error().code == storage::ErrorCode::Cancelled, "Stop before reading a cancelled request");
  std::cout << "Archive rows, dialog actions and backup reads passed" << std::endl;
  verifyDataDiscard(false,false);
  verifyDataDiscard(false,true);
  verifyDataDiscard(true,true);
  verifyDataDiscard(false,false,ArchiveFolderCase::Empty);
  verifyDataDiscard(true,true,ArchiveFolderCase::Empty);
  verifyDataDiscard(false,true,ArchiveFolderCase::Protected);
  verifyDataDiscard(false,true,ArchiveFolderCase::Replaced);
  verifyDataDiscard(false,true,ArchiveFolderCase::LateForeign);
  verifyDataDiscard(false,false,ArchiveFolderCase::AllFilesMissing);
  verifyDataDiscard(true,false,ArchiveFolderCase::Group);
  verifyDataDiscard(true,false,ArchiveFolderCase::GroupRefused);
  verifyDataDiscard(true,true,ArchiveFolderCase::GroupAfterMove);
  verifyDataDiscard(true,false,ArchiveFolderCase::ForeignNested);
  verifyDataDiscard(true,true,ArchiveFolderCase::LateNested);
  verifyDataDiscard(true,false,ArchiveFolderCase::IgnoreDefault);
  verifyDataDiscard(false,true,ArchiveFolderCase::IgnoreCustomTop);
  verifyDataDiscard(false,true,ArchiveFolderCase::IgnoreChanged);
  verifyDataDiscard(false,true,ArchiveFolderCase::IgnoreReplaced);
  verifyDataDiscard(false,false,ArchiveFolderCase::IgnoreTurkish);
  std::cout << "Archive data removal fixtures passed" << std::endl;
  verifyRestore({});
  verifyArchiveOptionTemplates({}, false);
  verifyArchiveOptionTemplates(storage::DownloadArchiveRestoreStage::StatePublished, true);
  verifyArchiveOptionTemplates(storage::DownloadArchiveRestoreStage::InventoryPublished, false);
  for (const auto test : {ArchiveScriptTest::Enabled, ArchiveScriptTest::Disabled, ArchiveScriptTest::FailedCommand,
      ArchiveScriptTest::MissingProvider, ArchiveScriptTest::DisabledPlugin, ArchiveScriptTest::Recovery,
      ArchiveScriptTest::ClearNetworks, ArchiveScriptTest::InvalidNetwork, ArchiveScriptTest::InvalidAttribute}) {
    verifyArchiveScriptActions(test);
  }
  verifyArchiveScriptTrackerOptions();
  verifyArchiveScriptAlerts(false);
  verifyArchiveScriptAlerts(true);
  verifyArchiveAlertDialog();
  verifyArchiveScriptPeerSources();
  verifyArchiveScriptFilePriorities();
  for (const auto test : {ArchiveFileSelectionTest::Skip, ArchiveFileSelectionTest::RoundTrip, ArchiveFileSelectionTest::Partial,
      ArchiveFileSelectionTest::Invalid, ArchiveFileSelectionTest::CompletedStep, ArchiveFileSelectionTest::Nested,
      ArchiveFileSelectionTest::Foreign}) { verifyArchiveFileSelection(test); }
  for (const auto test : {ArchivePathTest::SingleMove, ArchivePathTest::SingleRetarget, ArchivePathTest::SingleSame,
      ArchivePathTest::MultiMove, ArchivePathTest::MultiRetarget, ArchivePathTest::Sibling, ArchivePathTest::Oversized,
      ArchivePathTest::CompletedStep, ArchivePathTest::Nested, ArchivePathTest::Foreign, ArchivePathTest::SingleCase,
      ArchivePathTest::MultiCase, ArchivePathTest::InterruptedCase}) { verifyArchiveFilePath(test); }
  for (const auto test:{ArchiveSaveNameTest::SingleSuffix,ArchiveSaveNameTest::SingleOccupied,ArchiveSaveNameTest::SingleRecovered,ArchiveSaveNameTest::Folder,
      ArchiveSaveNameTest::FolderCollision,ArchiveSaveNameTest::FolderRecovered,ArchiveSaveNameTest::FolderCheckpointed}) {
    verifyArchiveSaveName(test);
  }
  std::cout << "Archive restore scripts and file path fixtures passed" << std::endl;
  verifyArchiveIpFilterScript();
  for (const auto test : {ArchiveCategoryTest::Create, ArchiveCategoryTest::Existing, ArchiveCategoryTest::Clear,
      ArchiveCategoryTest::Recover, ArchiveCategoryTest::Foreign}) { verifyArchiveCategoryScript(test); }
  for (const auto test : {ArchiveTrackerTest::HostFirst, ArchiveTrackerTest::PublishFirst, ArchiveTrackerTest::Cascade,
      ArchiveTrackerTest::Private, ArchiveTrackerTest::Disabled, ArchiveTrackerTest::Existing,
      ArchiveTrackerTest::Recovery, ArchiveTrackerTest::Foreign}) { verifyArchiveTrackerActions(test); }
  for (const auto test : {TagMoveTest::Complete, TagMoveTest::CompletedStep, TagMoveTest::StagedCheckpoint,
      TagMoveTest::Relocation, TagMoveTest::ForeignRelocation}) { verifyArchiveTagMoves(test); }
  for (const auto test : {MetainfoMoveTest::Only, MetainfoMoveTest::Both, MetainfoMoveTest::InterruptedFiles,
      MetainfoMoveTest::InterruptedRow, MetainfoMoveTest::Occupied, MetainfoMoveTest::OccupiedBackup,
      MetainfoMoveTest::Missing, MetainfoMoveTest::RenameCollision, MetainfoMoveTest::RenameInterrupted,
      MetainfoMoveTest::RenameCheckpointed, MetainfoMoveTest::RenameCase}) { verifyArchiveMetainfoMove(test); }
#ifdef __linux__
  QTemporaryDir metainfoMount(QStringLiteral("/dev/shm/biglybtc-metainfo-XXXXXX"));
  if (metainfoMount.isValid()) {
    verifyArchiveMetainfoMove(MetainfoMoveTest::InterruptedFiles, std::filesystem::path(metainfoMount.path().toStdU16String()));
    std::cout << "Metainfo move through /dev/shm passed\n";
  }
#endif
  std::cout << "Archive tag, tracker and metainfo fixtures passed" << std::endl;
  verifyRestore({}, false, false, false, MovedMetainfo::None, ArchiveLifecycle::ForceLast);
  verifyRestore(storage::DownloadArchiveRestoreStage::InventoryPublished, false, false, false,
      MovedMetainfo::None, ArchiveLifecycle::ClearLast);
  verifyRestore({}, false, false, false, MovedMetainfo::None, ArchiveLifecycle::Queue);
  verifyRestore({}, false, false, false, MovedMetainfo::None, ArchiveLifecycle::None, ArchiveMembership::Assign);
  verifyRestore(storage::DownloadArchiveRestoreStage::TagsPublished, false, false, false,
      MovedMetainfo::None, ArchiveLifecycle::None, ArchiveMembership::Assign);
  verifyRestore(storage::DownloadArchiveRestoreStage::InventoryPublished, false, false, false,
      MovedMetainfo::None, ArchiveLifecycle::None, ArchiveMembership::Pause);
  for (const auto membership : {ArchiveMembership::Pause, ArchiveMembership::Resume, ArchiveMembership::Stop, ArchiveMembership::Queue}) {
    verifyRestore({}, false, false, false, MovedMetainfo::None, ArchiveLifecycle::None, membership);
  }
  verifyRestore({}, true);
  verifyRestore({}, false, false, false, MovedMetainfo::OriginalStillPresent);
  verifyRestore({}, false, false, false, MovedMetainfo::Foreign);
  verifyRestore({}, false, false, false, MovedMetainfo::Valid);
  verifyRestore(storage::DownloadArchiveRestoreStage::JournalSynced, false, false, false, MovedMetainfo::Valid);
  verifyRestore({},false,true);
  verifyRestore(storage::DownloadArchiveRestoreStage::CatalogPublished,false,true);
  verifyRestore({},false,true,true);
  verifyRestore(storage::DownloadArchiveRestoreStage::CatalogPublished,false,true,true);
  for (const auto stage : {storage::DownloadArchiveRestoreStage::JournalSynced, storage::DownloadArchiveRestoreStage::StatePublished,
      storage::DownloadArchiveRestoreStage::InventoryPublished, storage::DownloadArchiveRestoreStage::CatalogPublished,
      storage::DownloadArchiveRestoreStage::TagsPublished}) {
    verifyRestore(stage);
  }
  std::cout << "Original archive rows, desktop restore selection, durable restoration and archive removal passed\n";
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
