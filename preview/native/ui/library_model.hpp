#pragma once
#include "transfer_duration.hpp"
#include "classic_status_settings.hpp"
#include "tag_strip_data.hpp"
#include <biglybtc/classic_column_catalog.hpp>
#include <QVariant>
#include <array>

#include <biglybtc/download_action.hpp>

#include <QAbstractTableModel>
#include <QHash>
#include <QMetaType>
#include <QString>

#include <memory>
#include <optional>
#include <vector>

namespace biglybtc::core { enum class QueueTorrentState; }

namespace biglybtc::ui {

struct Target {
  QString hash;
  quint64 generation = 0;
  bool operator==(const Target&) const = default;
};
using DownloadTargets = std::vector<Target>;
using FileIndices = std::vector<int>;
inline constexpr quint16 AllDownloadActions = (quint16{1} << core::DownloadActionCount) - 1;
constexpr quint16 downloadActionBit(core::DownloadAction action) noexcept {
  const auto ordinal = static_cast<unsigned>(action);
  return ordinal < core::DownloadActionCount ? static_cast<quint16>(quint16{1} << ordinal) : quint16{0};
}

struct FileItem {
  int index;
  QString path;
  qint64 bytes;
  int priority;
  bool skipped;
  bool padding;
  // Explicit space reclamation only; never implied by ordinary Skip.
  bool canCompact = false;
};
struct FileDetails {
  Target target;
  std::vector<FileItem> items;
  // Host authorizes a serialized retire/edit/readmit command.
  bool canEdit = false;
  // True only while this profile has no retained or uncertain torrent handles.
  bool canCompact = false;
  bool canPlay = false;
};
using FilePresentation = std::shared_ptr<const FileDetails>;
struct SavedSelectedValues {
  std::optional<qint64> bytes{};
  std::optional<qint64> remaining{};
  std::optional<qint32> percentThousandths{};
  quint32 defaults = 0;
  quint32 diagnostics = 0;
};
struct TrackerScrapeValues {qint32 seeds=-1,peers=-1;qint64 observedWallMillis=0;bool failed=false;};
struct MainlineEstimateValues {qint32 seeds=0,peers=0;qint64 startedWallMillis=0;};
struct RestoredTorrentTransfer {
  qint64 received = 0, sent = 0, discarded = 0, hashFailed = 0;
  std::optional<qint64> pendingSeedCredit{};
};
struct RestoredTorrentBadPayload {
  qint64 discarded = 0;
  qint64 hashFailed = 0;
};
struct LibraryItem {
  QString key;
  QString hash;
  QString name;
  QString state;
  std::optional<qint64> bytes{};
  std::optional<qint64> completed{};
  std::optional<qint64> received{};
  std::optional<qint64> sent{};
  bool canContinue = false;
  std::optional<qint64> savedPosition{};
  std::optional<SavedSelectedValues> savedSelected{};
  // Current Host-authorized actions. Saved state names grant no permissions.
  quint16 actionMask = 0;
  std::optional<MainlineEstimateValues> mainlineEstimate{};
  std::optional<TrackerScrapeValues> trackerScrape{};
  QString networkStatus{};
  // Passive current provider binding, never UI command authority.
  quint64 providerAdmission=0,providerGeneration=0;
  bool canRecheck=false;
  QString savePath{};
  std::optional<bool> assumedComplete{};
  QString trackerName{};
  std::array<QVariant,19> originalValues{};
  // Present only while the owning peer manager is downloading or seeding.
  std::optional<std::array<int, 2>> swarmConnections{};
  std::optional<qint64> goodReceived{};
  QString resumeStatus{};
  // Actual current provider observations, not restored counters or saved rates.
  std::optional<qint64> liveDownloadRate{},liveUploadRate{};
  std::optional<core::QueueTorrentState> publicActivity{};
  bool canArchive = false;
  bool canFindSubscriptions = false;
  std::optional<RestoredTorrentTransfer> restoredTransfer{};
  std::optional<RestoredTorrentBadPayload> restoredBadPayload{};
  std::optional<QString> localError{};
  bool rpcFailedScrape=false;
  // Activity and failure are independent of RPC status availability and error text.
  bool activeDownload = false, downloadError = false;
};
struct LibraryPresentation {
  quint64 revision = 0;
  std::vector<LibraryItem> items;
  TransferDisplaySettings units{};
  ClassicStatusSettings statusBar{};
  bool inlineDetails=true,detailsOnDoubleClick=true;
  bool expandedTorrentMenu = false;
  TagStripSettings tagStripSettings{};TagStripPresentation tagStrip{};QString tagStripFailure;
  bool ratingPersonalSort=false;
  bool confirmExit=false;
  std::size_t activeChecks=0;
  std::size_t startupDone=0,startupTotal=0;
};
using Presentation = std::shared_ptr<const LibraryPresentation>;
struct Telemetry {
  Target target;
  qint64 completed;
  qint64 down;
  qint64 up;
  QString state;
  std::optional<std::array<int, 2>> swarmConnections{};
};
struct Details {
  Target target;
  QString name;
  qint64 bytes;
  FilePresentation files{};
};

class LibraryModel final : public QAbstractTableModel {
  Q_OBJECT
public:
  static constexpr int Columns = static_cast<int>(core::ClassicColumnCatalog.size());
  static constexpr int KeyRole = Qt::UserRole + 1;
  static constexpr int CompletionRole = Qt::UserRole + 2;
  static constexpr int HashRole=Qt::UserRole+3,CategoryRole=Qt::UserRole+4;
  static constexpr std::size_t MaximumRows = 100000;
  explicit LibraryModel(QObject* parent = nullptr);
  int rowCount(const QModelIndex& parent = {}) const override;
  int columnCount(const QModelIndex& parent = {}) const override;
  QVariant data(const QModelIndex&, int role) const override;
  QVariant headerData(int section, Qt::Orientation, int role) const override;
  bool apply(const Presentation& snapshot);
  bool apply(const Telemetry& update);
  bool apply(const Details& details);
  std::optional<bool> completionAt(int row) const;
  std::optional<Target> targetAt(int row) const;
  int compareNames(int left, int right, Qt::CaseSensitivity sensitivity) const {
    return QString::compare(rows_.at(static_cast<std::size_t>(left)).item.name,
        rows_.at(static_cast<std::size_t>(right)).item.name, sensitivity);
  }
  int rowFor(const QString& hash) const;
  bool accepts(const Target& target) const;
  bool canContinue(const Target& target) const;
  bool canRecheck(const Target& target) const;
  bool canArchive(const Target& target) const;
  bool canFindSubscriptions(const Target& target) const;
  bool hasDetails(const Target& target) const;
  quint64 revision() const noexcept { return revision_; }
  quint16 permittedActions(const Target&) const;
  quint16 permittedActionsAt(int row) const;
private:
  struct Row {
    LibraryItem item;
    std::optional<qint64> down{};
    std::optional<qint64> up{};
  };
  std::vector<Row> rows_;
  QHash<QString, int> byHash_;
  quint64 revision_ = 0;
  TransferDisplaySettings units_{};
};
} // namespace biglybtc::ui

Q_DECLARE_METATYPE(biglybtc::ui::Target)
Q_DECLARE_METATYPE(biglybtc::ui::DownloadTargets)
Q_DECLARE_METATYPE(biglybtc::ui::FileIndices)
Q_DECLARE_METATYPE(biglybtc::core::DownloadAction)
Q_DECLARE_METATYPE(biglybtc::ui::Presentation)
Q_DECLARE_METATYPE(biglybtc::ui::Telemetry)
Q_DECLARE_METATYPE(biglybtc::ui::Details)
