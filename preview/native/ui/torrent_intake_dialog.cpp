#include "torrent_intake_dialog.hpp"
#include <QAbstractTableModel>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QUrl>
#include <QSpinBox>
#include <QSignalBlocker>
#include <QTableView>
#include <QVBoxLayout>
#include <algorithm>
#include <limits>

namespace biglybtc::ui {
namespace {
bool path(const QString& value) {
  return !value.trimmed().isEmpty()&&value.size()<=4096&&!value.contains(QChar(u'\0'))&&QDir::isAbsolutePath(value);
}
bool metadataPath(const QString& value){return path(value)&&value.endsWith(QStringLiteral(".torrent"),Qt::CaseInsensitive);}
bool saveName(const QString& value) {
  if(value.isEmpty()){return true;}const auto bytes=value.toUtf8();
  return QString::fromUtf8(bytes)==value&&core::validTorrentIntakeSaveName(std::string_view(bytes.constData(),static_cast<std::size_t>(bytes.size())));
}
bool trackerDraft(const QString& text,core::TorrentIntakeTrackerTiers& result) {
  if(text.size()>static_cast<qsizetype>(core::MaximumIntakeTrackerBytes)){return false;}
  std::vector<std::string> tier;
  for(const auto& raw:text.split(u'\n')){
    const auto line=raw.trimmed();
    if(line.isEmpty()){if(!tier.empty()){result.push_back(std::move(tier));tier.clear();}continue;}
    const auto url=QUrl(line,QUrl::StrictMode);
    if(!url.isValid()||url.host().isEmpty()){return false;}
    tier.push_back(line.toStdString());
    if(tier.size()>core::MaximumIntakeTrackers||result.size()>core::MaximumIntakeTrackerTiers){return false;}
  }
  if(!tier.empty()){result.push_back(std::move(tier));}return core::validTorrentIntakeTrackerTiers(result);
}
QString trackerText(const core::TorrentIntakeTrackerFields& fields) {
  auto tiers=fields.tiers;bool found=false;
  for(const auto& tier:tiers){found|=std::ranges::find(tier,fields.announce)!=tier.end();}
  if(!fields.announce.empty()&&!fields.announce.starts_with("dht://")&&!found){tiers.insert(tiers.begin(),{fields.announce});}
  QStringList groups;for(const auto& tier:tiers){QStringList urls;for(const auto& url:tier){urls.push_back(QString::fromStdString(url));}if(!urls.empty()){groups.push_back(urls.join(u'\n'));}}
  return groups.join(QStringLiteral("\n\n"));
}
quint64 nextIntakeRequest() noexcept {
  // GUI-thread only, process-wide so destroying/reopening a dialog never reuses
  // a still-retained Host preview token in this or another Window.
  static quint64 next=0;
  return next==std::numeric_limits<quint64>::max()?0:++next;
}
}
class IntakeFileModel final:public QAbstractTableModel {
public:
  explicit IntakeFileModel(QObject* parent):QAbstractTableModel(parent){}
  TorrentIntakePresentation source;
  std::vector<compat::FilePolicy> draft;
  std::vector<std::optional<std::string>> destinations;bool destinationsEdited=false;
  void apply(TorrentIntakePresentation value) {
    QPointer<IntakeFileModel> guard(this);beginResetModel();if(!guard){return;}
    source=std::move(value);draft.clear();destinations.clear();destinationsEdited=false;
    if(source){for(const auto& row:source->files){draft.push_back({row.padding,0});destinations.emplace_back();}for(const auto& value:source->initialDestinations){destinations[value.index]=value.path;}}
    endResetModel();
  }
  int rowCount(const QModelIndex& parent={})const override{return parent.isValid()||!source?0:static_cast<int>(source->files.size());}
  int columnCount(const QModelIndex& parent={})const override{return parent.isValid()?0:5;}
  QVariant headerData(int section,Qt::Orientation direction,int role)const override {
    if(direction!=Qt::Horizontal||role!=Qt::DisplayRole||section<0||section>=5){return {};}
    const QStringList labels{tr("Download"),tr("Path"),tr("Size (bytes)"),tr("Priority"),tr("File destination")};return labels[section];
  }
  QVariant data(const QModelIndex& at,int role)const override {
    if(!at.isValid()||at.row()<0||at.row()>=rowCount()||at.column()<0||at.column()>=5){return {};}
    const auto n=static_cast<std::size_t>(at.row());const auto& row=source->files[n];
    if(role==Qt::UserRole+1){return row.index;}
    if(at.column()==0&&role==Qt::CheckStateRole){return draft[n].skipped?Qt::Unchecked:Qt::Checked;}
    if(at.column()==4&&(role==Qt::DisplayRole||role==Qt::EditRole||role==Qt::AccessibleTextRole)){return destinations[n]?QString::fromUtf8(destinations[n]->data(),static_cast<qsizetype>(destinations[n]->size())):role==Qt::EditRole?QString{}:tr("Original path");}
    if(at.column()==4&&role==Qt::ToolTipRole){return tr("Absolute file path; empty restores the original path. The original filename conversion rules apply to the final name. This does not move existing files.");}
    if(role!=Qt::DisplayRole&&role!=Qt::AccessibleTextRole){return {};}
    switch(at.column()){
      case 0:return row.padding?tr("Padding"):QString{};
      case 1:return row.path;
      case 2:return row.bytes;
      case 3:return draft[n].priority>0?tr("High"):draft[n].priority<0?tr("Low"):tr("Normal");
    }
    return {};
  }
  Qt::ItemFlags flags(const QModelIndex& at)const override {
    if(!at.isValid()||at.row()<0||at.row()>=rowCount()){return Qt::NoItemFlags;}
    auto result=Qt::ItemIsEnabled|Qt::ItemIsSelectable;
    if(at.column()==0&&!source->files[static_cast<std::size_t>(at.row())].padding){result|=Qt::ItemIsUserCheckable;}
    if(at.column()==4&&!source->files[static_cast<std::size_t>(at.row())].padding){result|=Qt::ItemIsEditable;}
    return result;
  }
  bool setData(const QModelIndex& at,const QVariant& value,int role)override {
    if(role==Qt::EditRole&&at.column()==4&&at.row()>=0&&at.row()<rowCount()&&!source->files[static_cast<std::size_t>(at.row())].padding){
      const auto text=value.toString();const auto utf8=text.toUtf8();if(QString::fromUtf8(utf8)!=text||(!text.isEmpty()&&!core::validTorrentIntakeFilePath(std::string_view(utf8.constData(),static_cast<std::size_t>(utf8.size()))))){return false;}
      const auto n=static_cast<std::size_t>(at.row());const auto candidate=text.isEmpty()?std::optional<std::string>{}:std::optional{utf8.toStdString()};core::TorrentIntakeFileDestinations bounded;
      for(std::size_t k=0;k<destinations.size();++k){const auto& path=k==n?candidate:destinations[k];if(path){bounded.push_back({static_cast<std::uint32_t>(k),*path});}}
      if(!core::validTorrentIntakeFileDestinations(bounded)){return false;}destinations[n]=candidate;destinationsEdited=true;emit dataChanged(index(at.row(),4),index(at.row(),4));return true;
    }
    if(role!=Qt::CheckStateRole||at.column()!=0||at.row()<0||at.row()>=rowCount()
        ||source->files[static_cast<std::size_t>(at.row())].padding
        ||(value.toInt()!=Qt::Checked&&value.toInt()!=Qt::Unchecked)){return false;}
    auto& row=draft[static_cast<std::size_t>(at.row())];row.skipped=value.toInt()!=Qt::Checked;
    if(row.skipped){row.priority=0;}
    emit dataChanged(index(at.row(),0),index(at.row(),3));return true;
  }
  void priority(const QModelIndexList& indices,int value) {
    int first=rowCount(),last=-1;
    for(const auto& at:indices){if(at.row()<0||at.row()>=rowCount()){continue;}
      const auto n=static_cast<std::size_t>(at.row());
      if(!source->files[n].padding&&!draft[n].skipped){draft[n].priority=value;first=std::min(first,at.row());last=std::max(last,at.row());}}
    if(last>=0){emit dataChanged(index(first,3),index(last,3));}
  }
  std::optional<core::TorrentIntakeFileDestinations> targetDraft()const {
    if(!destinationsEdited){return std::nullopt;}core::TorrentIntakeFileDestinations result;for(std::size_t n=0;n<destinations.size();++n){if(destinations[n]){result.push_back({static_cast<std::uint32_t>(n),*destinations[n]});}}return result;
  }
  qint64 selectedBytes()const {
    qint64 result=0;if(!source){return result;}
    for(std::size_t n=0;n<draft.size();++n){if(!draft[n].skipped&&!source->files[n].padding){result+=source->files[n].bytes;}}
    return result;
  }
};
TorrentIntakeDialog::TorrentIntakeDialog(QWidget* parent):QDialog(parent) {
  setObjectName(QStringLiteral("torrent-import-dialog"));setWindowTitle(tr("Open Torrent File"));
  auto* layout=new QVBoxLayout(this);auto* form=new QFormLayout;
  network_=new QLabel(this);network_->setObjectName(QStringLiteral("import-network-context"));network_->hide();layout->addWidget(network_);
  networkRow_=new QWidget(this);auto* networkLayout=new QHBoxLayout(networkRow_);networkLayout->setContentsMargins(0,0,0,0);
  networkLayout->addWidget(new QLabel(tr("Network:"),networkRow_));
  networkChoice_=new QComboBox(networkRow_);networkChoice_->setObjectName(QStringLiteral("import-network"));networkChoice_->setAccessibleName(tr("Torrent network"));
  networkChoice_->addItem(tr("Public"),static_cast<int>(TorrentIntakeNetwork::Public));
  networkChoice_->addItem(tr("I2P"),static_cast<int>(TorrentIntakeNetwork::I2p));
  networkLayout->addWidget(networkChoice_);networkLayout->addStretch();networkRow_->hide();layout->addWidget(networkRow_);
  // Apply mode restrictions on the queued render, outside Qt's combo setter.
  connect(networkChoice_,&QComboBox::currentIndexChanged,this,[this]{++revision_;schedule();});
  auto* sourceRow=new QWidget(this);auto* sourceLayout=new QHBoxLayout(sourceRow);sourceLayout->setContentsMargins(0,0,0,0);
  source_=new QLineEdit(sourceRow);source_->setObjectName(QStringLiteral("import-source"));source_->setMaxLength(4096);source_->setAccessibleName(tr("Torrent file"));
  auto* sourceBrowse=new QPushButton(tr("Browse…"),sourceRow);sourceBrowse_=sourceBrowse;sourceBrowse->setObjectName(QStringLiteral("import-browse-torrent"));
  load_=new QPushButton(tr("Load files"),sourceRow);load_->setObjectName(QStringLiteral("import-load-files"));
  sourceLayout->addWidget(source_,1);sourceLayout->addWidget(sourceBrowse);sourceLayout->addWidget(load_);
  form->addRow(tr("Torrent file:"),sourceRow);
  auto* destinationRow=new QWidget(this);auto* destinationLayout=new QHBoxLayout(destinationRow);destinationLayout->setContentsMargins(0,0,0,0);
  destination_=new QLineEdit(destinationRow);destination_->setObjectName(QStringLiteral("import-destination"));destination_->setMaxLength(4096);destination_->setAccessibleName(tr("Download directory"));
  auto* destinationBrowse=new QPushButton(tr("Browse…"),destinationRow);destinationBrowse->setObjectName(QStringLiteral("import-browse-destination"));
  destinationLayout->addWidget(destination_,1);destinationLayout->addWidget(destinationBrowse);
  form->addRow(tr("Download directory:"),destinationRow);
  saveName_=new QLineEdit(this);saveName_->setObjectName(QStringLiteral("import-save-name"));saveName_->setMaxLength(255);saveName_->setAccessibleName(tr("Destination file or folder name"));
  saveName_->setPlaceholderText(tr("Original torrent name"));saveName_->setToolTip(tr("Leave empty to keep the original name. One file name or top-level folder name only. Existing renamed targets are not overwritten. Verify-existing mode can authenticate complete data at this name."));
  form->addRow(tr("Save as:"),saveName_);layout->addLayout(form);
  connect(saveName_,&QLineEdit::textChanged,this,[this]{++revision_;schedule();});
  table_=new QTableView(this);table_->setObjectName(QStringLiteral("import-file-table"));table_->setAccessibleName(tr("Files to download"));
  model_=new IntakeFileModel(this);table_->setModel(model_);table_->setSelectionBehavior(QAbstractItemView::SelectRows);
  table_->setSelectionMode(QAbstractItemView::ExtendedSelection);table_->setAlternatingRowColors(true);table_->verticalHeader()->hide();
  table_->horizontalHeader()->setSectionResizeMode(1,QHeaderView::Stretch);
  table_->horizontalHeader()->setSectionResizeMode(4,QHeaderView::Stretch);
  for(int column:{0,2,3}){table_->horizontalHeader()->setSectionResizeMode(column,QHeaderView::ResizeToContents);}
  layout->addWidget(table_,1);
  auto* priorities=new QHBoxLayout;priorities->addWidget(new QLabel(tr("Selected files:"),this));
  priority_=new QComboBox(this);priority_->setObjectName(QStringLiteral("import-file-priority"));
  priority_->addItem(tr("Normal"),0);priority_->addItem(tr("High"),1);priority_->addItem(tr("Low"),-1);
  auto* applyPriority=new QPushButton(tr("Set priority"),this);applyPriority->setObjectName(QStringLiteral("import-apply-priority"));
  priorities->addWidget(priority_);priorities->addWidget(applyPriority);priorities->addStretch();layout->addLayout(priorities);
  startMode_=new QComboBox(this);startMode_->setObjectName(QStringLiteral("import-start-mode"));startMode_->setAccessibleName(tr("Start mode"));
  startMode_->addItem(tr("Queued"),static_cast<int>(TorrentIntakeStartMode::Queued));
  startMode_->addItem(tr("Stopped"),static_cast<int>(TorrentIntakeStartMode::Stopped));
  startMode_->addItem(tr("Paused"),static_cast<int>(TorrentIntakeStartMode::Paused));
  startMode_->addItem(tr("Forced"),static_cast<int>(TorrentIntakeStartMode::Forced));
  startMode_->addItem(tr("Verify existing data, then seed"),static_cast<int>(TorrentIntakeStartMode::VerifySeeding));
  startMode_->addItem(tr("Verify selected existing data, then serve"),static_cast<int>(TorrentIntakeStartMode::VerifySelected));
  startMode_->addItem(tr("Allocate, then stop"),static_cast<int>(TorrentIntakeStartMode::AllocateStopped));
  startMode_->addItem(tr("Allocate, then pause"),static_cast<int>(TorrentIntakeStartMode::AllocatePaused));
  startMode_->setToolTip(tr("Queued follows queue rules. Paused waits for Resume. Forced bypasses ordinary queue limits."));
  auto* startRow=new QFormLayout;startRow->addRow(tr("Start mode:"),startMode_);layout->addLayout(startRow);
  connect(startMode_,&QComboBox::currentIndexChanged,this,[this]{++revision_;schedule();});
  sequential_=new QCheckBox(tr("Download pieces in order"),this);sequential_->setObjectName(QStringLiteral("import-sequential"));
  sequential_->setAccessibleName(tr("Sequential download"));sequential_->setToolTip(tr("Request pieces in order. Existing saved torrent preferences are kept."));
  layout->addWidget(sequential_);connect(sequential_,&QCheckBox::toggled,this,[this]{++revision_;schedule();});
  auto* limits=new QFormLayout;
  const auto rate=[this](const QString& name){
    auto* box=new QSpinBox(this);box->setObjectName(name);box->setRange(0,static_cast<int>(core::MaximumTorrentIntakeRate/1024));
    box->setSuffix(tr(" KiB/s"));box->setSpecialValueText(tr("Unlimited"));box->setToolTip(tr("This torrent only. 1 KiB = 1024 bytes; zero is unlimited."));
    connect(box,&QSpinBox::valueChanged,this,[this]{++revision_;schedule();});return box;
  };
  downloadLimit_=rate(QStringLiteral("import-download-limit"));uploadLimit_=rate(QStringLiteral("import-upload-limit"));
  downloadLimit_->setAccessibleName(tr("Torrent download limit"));uploadLimit_->setAccessibleName(tr("Torrent upload limit"));
  limits->addRow(tr("Download limit:"),downloadLimit_);limits->addRow(tr("Upload limit:"),uploadLimit_);layout->addLayout(limits);
  editTrackers_=new QCheckBox(tr("Edit tracker tiers"),this);editTrackers_->setObjectName(QStringLiteral("import-edit-trackers"));layout->addWidget(editTrackers_);
  trackers_=new QPlainTextEdit(this);trackers_->setObjectName(QStringLiteral("import-trackers"));trackers_->setAccessibleName(tr("Tracker tiers"));
  trackers_->setPlaceholderText(tr("One tracker URL per line; separate tiers with an empty line."));trackers_->setMaximumHeight(92);trackers_->setReadOnly(true);
  trackers_->setToolTip(tr("HTTP, HTTPS or UDP URLs. Empty removes trackers; this does not enable DHT. Unchecked keeps the torrent's original tracker fields."));layout->addWidget(trackers_);
  connect(editTrackers_,&QCheckBox::toggled,this,[this]{++revision_;schedule();});
  connect(trackers_,&QPlainTextEdit::textChanged,this,[this]{++revision_;schedule();});
  status_=new QLabel(this);status_->setObjectName(QStringLiteral("import-file-status"));status_->setTextFormat(Qt::PlainText);status_->setWordWrap(true);layout->addWidget(status_);
  auto* buttons=new QDialogButtonBox(QDialogButtonBox::Open|QDialogButtonBox::Cancel,this);add_=buttons->button(QDialogButtonBox::Open);add_->setObjectName(QStringLiteral("import-confirm"));layout->addWidget(buttons);
  connect(buttons,&QDialogButtonBox::accepted,this,&TorrentIntakeDialog::accept);connect(buttons,&QDialogButtonBox::rejected,this,&TorrentIntakeDialog::reject);
  connect(load_,&QPushButton::clicked,this,&TorrentIntakeDialog::requestPreview);
  connect(source_,&QLineEdit::textChanged,this,[this]{if(!committing_){preview_.reset();loading_=false;failure_.clear();}++revision_;schedule();});
  connect(destination_,&QLineEdit::textChanged,this,[this]{schedule();});
  connect(model_,&QAbstractItemModel::dataChanged,this,[this]{schedule();},Qt::QueuedConnection);
  connect(sourceBrowse,&QPushButton::clicked,this,[this]{
    if(ownedReview_){return;}
    QPointer<TorrentIntakeDialog> guard(this);
    const auto session = session_;
    const auto selected=QFileDialog::getOpenFileName(this,tr("Open Torrent File"),{},tr("Torrent files (*.torrent)"));
    if (!guard || session_ != session || ownedReview_ || !source_ || selected.isEmpty()) {
      return;
    }
    source_->setText(selected);
    if (guard && session_ == session && source_ && source_->text() == selected) {
      requestPreview();
    }
  });
  connect(destinationBrowse,&QPushButton::clicked,this,[this]{
    QPointer<TorrentIntakeDialog> guard(this);
    const auto selected=QFileDialog::getExistingDirectory(this,tr("Download directory"),destination_?destination_->text():QString{});
    if(guard&&destination_&&!selected.isEmpty()){destination_->setText(selected);}
  });
  connect(applyPriority,&QPushButton::clicked,this,[this]{
    if(!busy_&&!pending()&&model_&&table_&&table_->selectionModel()&&priority_){
      model_->priority(table_->selectionModel()->selectedRows(),priority_->currentData().toInt());
    }
  });
  resize(800,680);schedule();
}
bool TorrentIntakeDialog::beginSession(quint64 session,QString directory) {
  if(!session||session<session_||committing_){return false;}
  const bool leavingOwned=ownedReview_;ownedReview_=false;
  QPointer<TorrentIntakeDialog> guard(this);
  const auto current=[&]{return guard&&session_==session;};
  if(session!=session_||leavingOwned){
    session_=session;request_={};preview_.reset();loading_=false;failure_.clear();++revision_;
    if(downloadLimit_){downloadLimit_->setValue(0);}if(!current()){return false;}
    if(uploadLimit_){uploadLimit_->setValue(0);}if(!current()){return false;}
    if(sequential_){sequential_->setChecked(false);}if(!current()){return false;}
    if(startMode_&&startMode_->currentIndex()!=0){
      // Qt6.12 emits indexChanged before finishing private text/accessibility
      // work. Deliver notifications only once that setter stack has returned.
      QPointer<QComboBox> mode=startMode_;const auto oldText=mode->currentText();const bool wasBlocked=mode->signalsBlocked();
      {QSignalBlocker blocked(mode.data());mode->setCurrentIndex(0);if(!mode){blocked.dismiss();}}
      if(!current()||!mode||startMode_!=mode){return false;}
      const int index=mode->currentIndex();const auto text=mode->currentText();const auto revision=revision_;
      const auto same=[&]{return current()&&mode&&startMode_==mode&&mode->currentIndex()==index&&mode->currentText()==text;};
      if(!wasBlocked){
        emit mode->currentIndexChanged(index);
        if(!same()||revision_!=revision+1){return false;}
        if(text!=oldText){emit mode->currentTextChanged(text);if(!same()||revision_!=revision+1){return false;}}
      }
    }
    if(!current()||!setNetworkContext()){return false;}
    if(editTrackers_){editTrackers_->setChecked(false);}if(!current()){return false;}
    if(!setTrackerDraftText({})||!current()){return false;}
    if(!setSaveNameText({})||!current()){return false;}
  }
  if(destination_&&destination_->text().isEmpty()){destination_->setText(directory);}
  if(!current()){return false;}schedule();return true;
}
bool TorrentIntakeDialog::beginOwnedReview(TorrentIntakePresentation packet,QString directory) {
  if(!validTorrentIntake(packet)||committing_||!beginSession(packet->source.session,std::move(directory))){return false;}
  QPointer<TorrentIntakeDialog> alive(this);const auto session=session_;
  const auto current=[&]{return alive&&session_==session&&!committing_;};
  // UI preload is presentation only. The worker retains the actual source/result
  // handle, inspected metadata and owned file until a current stopped commit.
  ownedReview_=true;loading_=false;failure_.clear();request_=packet->source;preview_=std::move(packet);++revision_;
  {QSignalBlocker blocked(source_.data());source_->setText(request_.metadata);if(!source_){blocked.dismiss();}}
  if(!current()){return false;}
  {QSignalBlocker blocked(startMode_.data());startMode_->setCurrentIndex(startMode_->findData(static_cast<int>(TorrentIntakeStartMode::Stopped)));if(!startMode_){blocked.dismiss();}}
  if(!current()||!setNetworkContext()||!setSaveNameText({})||!resetTrackerDraft()){return false;}
  schedule();return current();
}
void TorrentIntakeDialog::invalidateSession() {
  session_=0;ownedReview_=false;loading_=false;committing_=false;request_={};preview_.reset();failure_.clear();++revision_;
  QDialog::reject();
}
void TorrentIntakeDialog::setBusy(bool busy){busy_=busy;schedule();}
void TorrentIntakeDialog::requestPreview() {
  if(ownedReview_||!session_||busy_||pending()||!source_||!metadataPath(source_->text())||nextRequest_==std::numeric_limits<quint64>::max()){return;}
  const auto next=nextIntakeRequest();
  if(!next){nextRequest_=std::numeric_limits<quint64>::max();schedule();return;}
  nextRequest_=next;request_={session_,next,source_->text()};loading_=true;preview_.reset();failure_.clear();++revision_;schedule();
  emit previewRequested(request_);
}
void TorrentIntakeDialog::setPreview(TorrentIntakePresentation packet) {
  if(!loading_||!packet||packet->source!=request_||packet->source.session!=session_||!source_||source_->text()!=request_.metadata){return;}
  loading_=false;++revision_;
  if(!validTorrentIntake(packet)){preview_.reset();failure_=packet->failure.isEmpty()?tr("The torrent file list could not be loaded."):packet->failure;}
  else{preview_=std::make_shared<const TorrentIntakePacket>(*packet);failure_.clear();}
  if(!setNetworkContext()||!setSaveNameText({})||!resetTrackerDraft()){return;}schedule();
}
std::optional<TorrentIntakeNetwork> TorrentIntakeDialog::requestedNetwork()const {
  if(preview_&&preview_->i2pOnly){return TorrentIntakeNetwork::I2p;}
  if(!preview_||(!preview_->i2pAvailable&&!preview_->mixedAvailable)){return TorrentIntakeNetwork::Public;}
  if(!networkChoice_){return std::nullopt;}
  bool valid=false;const auto value=networkChoice_->currentData().toInt(&valid);
  if(!valid||(value!=static_cast<int>(TorrentIntakeNetwork::Public)
      &&!(value==static_cast<int>(TorrentIntakeNetwork::I2p)&&preview_->i2pAvailable)
      &&!(value==static_cast<int>(TorrentIntakeNetwork::Mixed)&&preview_->mixedAvailable))){return std::nullopt;}
  return static_cast<TorrentIntakeNetwork>(value);
}
bool TorrentIntakeDialog::setNetworkContext() {
  const auto session=session_;const auto frame=preview_;QPointer<TorrentIntakeDialog> guard(this);
  QPointer<QComboBox> choice=networkChoice_;
  const auto current=[&]{return guard&&session_==session&&preview_==frame&&choice&&networkChoice_==choice&&networkRow_&&network_;};
  if(!current()){return false;}
  const bool only=frame&&frame->i2pOnly,available=frame&&(frame->i2pAvailable||frame->mixedAvailable)&&!only;
  {
    QSignalBlocker blocked(choice.data());
    const auto alive=[&]{if(!choice){blocked.dismiss();}return current();};
    bool removedSelection=false;
    const bool includeI2p=!available||frame->i2pAvailable,includeMixed=available&&frame->mixedAvailable;
    for(const auto candidate:{TorrentIntakeNetwork::I2p,TorrentIntakeNetwork::Mixed}){
      const auto index=choice->findData(static_cast<int>(candidate));
      const bool include=candidate==TorrentIntakeNetwork::I2p?includeI2p:includeMixed;
      if(include&&index<0){choice->addItem(candidate==TorrentIntakeNetwork::I2p?tr("I2P"):tr("Public + I2P"),static_cast<int>(candidate));if(!alive()){return false;}}
      else if(!include&&index>=0){removedSelection|=index==choice->currentIndex();choice->removeItem(index);if(!alive()){return false;}}
    }
    if(!available||removedSelection){
      choice->setCurrentIndex(choice->findData(static_cast<int>(only?TorrentIntakeNetwork::I2p:TorrentIntakeNetwork::Public)));
      if(!alive()){return false;}
    }
  }
  networkRow_->setVisible(available);if(!current()){return false;}
  network_->setText(only?tr("Network: I2P only"):QString{});if(!current()){return false;}
  network_->setVisible(only);if(!current()){return false;}
  const auto selected=requestedNetwork();
  return setI2pContext(selected&&*selected==TorrentIntakeNetwork::I2p);
}
bool TorrentIntakeDialog::setI2pContext(bool i2pOnly) {
  const bool coexistPublic=preview_&&(preview_->i2pAvailable||preview_->mixedAvailable)&&!preview_->i2pOnly&&!i2pOnly;
  if(i2pContext_==i2pOnly&&coexistPublicContext_==coexistPublic){return true;}
  const auto session=session_;const auto frame=preview_;QPointer<TorrentIntakeDialog> guard(this);
  QPointer<QComboBox> mode=startMode_;if(!mode||!network_){return false;}
  const auto current=[&]{return guard&&session_==session&&preview_==frame&&mode&&startMode_==mode&&network_;};
  bool validMode=false;const auto previous=mode->currentData().toInt(&validMode);
  const auto maximum=i2pOnly?TorrentIntakeStartMode::Paused:coexistPublic?TorrentIntakeStartMode::Forced:TorrentIntakeStartMode::AllocatePaused;
  const bool supported=validMode&&previous>=static_cast<int>(TorrentIntakeStartMode::Queued)&&previous<=static_cast<int>(maximum);
  const auto selected=supported?previous:static_cast<int>(TorrentIntakeStartMode::Stopped);
  {
    // Preserve supported user intent across worker-derived context changes.
    // Unsupported modes fall back to Stopped. Block synchronous Qt callbacks.
    QSignalBlocker blocked(mode.data());
    const auto alive=[&]{if(!mode){blocked.dismiss();}return current();};
    mode->setItemText(0,tr("Queued"));if(!alive()){return false;}
    while(mode->count()>3){mode->removeItem(mode->count()-1);if(!alive()){return false;}}
    if(!i2pOnly){
      mode->addItem(tr("Forced"),static_cast<int>(TorrentIntakeStartMode::Forced));if(!alive()){return false;}
      if(!coexistPublic){
        mode->addItem(tr("Verify existing data, then seed"),static_cast<int>(TorrentIntakeStartMode::VerifySeeding));if(!alive()){return false;}
        mode->addItem(tr("Verify selected existing data, then serve"),static_cast<int>(TorrentIntakeStartMode::VerifySelected));if(!alive()){return false;}
        mode->addItem(tr("Allocate, then stop"),static_cast<int>(TorrentIntakeStartMode::AllocateStopped));if(!alive()){return false;}
        mode->addItem(tr("Allocate, then pause"),static_cast<int>(TorrentIntakeStartMode::AllocatePaused));if(!alive()){return false;}
      }
    }
    mode->setCurrentIndex(mode->findData(selected));if(!alive()){return false;}
  }
  i2pContext_=i2pOnly;coexistPublicContext_=coexistPublic;
  mode->setToolTip(i2pOnly?tr("Queued follows the original queue rules over I2P. Paused waits for Resume.")
      :tr("Queued follows queue rules. Paused waits for Resume. Forced bypasses ordinary queue limits."));if(!current()){return false;}
  setWindowTitle(i2pOnly?tr("Open Torrent File — I2P"):tr("Open Torrent File"));if(!current()){return false;}
  return current();
}
bool TorrentIntakeDialog::setSaveNameText(const QString& value) {
  const auto session=session_;const auto frame=preview_;QPointer<TorrentIntakeDialog> guard(this);QPointer<QLineEdit> editor=saveName_;
  if(!editor){return false;}const bool changed=editor->text()!=value,wasBlocked=editor->signalsBlocked();if(!changed){return true;}
  {QSignalBlocker blocked(editor.data());editor->setText(value);if(!editor){blocked.dismiss();}}
  const auto same=[&]{return guard&&session_==session&&preview_==frame&&editor&&saveName_==editor&&editor->text()==value;};
  if(!same()){return false;}const auto revision=revision_;
  if(!wasBlocked){emit editor->textChanged(value);if(!same()||revision_!=revision+1){return false;}}return same();
}
bool TorrentIntakeDialog::setTrackerDraftText(const QString& value) {
  const auto session=session_;const auto frame=preview_;QPointer<TorrentIntakeDialog> guard(this);QPointer<QPlainTextEdit> editor=trackers_;
  if(!editor){return false;}const bool changed=editor->toPlainText()!=value,wasBlocked=editor->signalsBlocked();
  if(!changed){return true;}
  {QSignalBlocker blocked(editor.data());editor->setPlainText(value);if(!editor){blocked.dismiss();}}
  const auto same=[&]{return guard&&session_==session&&preview_==frame&&editor&&trackers_==editor&&editor->toPlainText()==value;};
  if(!same()){return false;}
  const auto revision=revision_;if(changed&&!wasBlocked){emit editor->textChanged();if(!same()||revision_!=revision+1){return false;}}
  return same();
}
bool TorrentIntakeDialog::resetTrackerDraft() {
  const auto frame=preview_;const auto session=session_;QPointer<TorrentIntakeDialog> guard(this);
  const auto current=[&]{return guard&&session_==session&&preview_==frame;};
  const auto text=frame&&frame->trackers?trackerText(*frame->trackers):QString{};
  if(editTrackers_){editTrackers_->setChecked(false);}if(!current()||!editTrackers_){return false;}
  return current()&&setTrackerDraftText(text);
}
void TorrentIntakeDialog::rejectPreview(const TorrentIntakeRequest& request) {
  if(!loading_||request!=request_){return;}loading_=false;failure_=tr("The file list could not be loaded. Try again when the client is ready.");++revision_;schedule();
}
void TorrentIntakeDialog::rejectSubmission(const TorrentIntakeSubmission& submission) {
  if(!committing_||!preview_||submission.session!=session_||submission.request!=request_.request||submission.revision!=preview_->revision){return;}
  committing_=false;failure_=tr("The torrent could not be added. Your file choices were kept.");++revision_;schedule();
}
void TorrentIntakeDialog::setResult(TorrentIntakeResultPresentation packet) {
  if(!committing_||!packet||!preview_||packet->session!=session_||packet->request!=request_.request||packet->revision!=preview_->revision){return;}
  committing_=false;++revision_;
  if(packet->imported){QDialog::accept();return;}
  failure_=packet->failure.isEmpty()?tr("The torrent could not be added. Your file choices were kept."):packet->failure;schedule();
}
void TorrentIntakeDialog::schedule() {
  if(queued_){return;}queued_=true;
  QMetaObject::invokeMethod(this,[this]{queued_=false;render();},Qt::QueuedConnection);
}
void TorrentIntakeDialog::render() {
  const auto revision=revision_;const auto frame=preview_;QPointer<TorrentIntakeDialog> guard(this);
  const auto current=[&]{return guard&&revision_==revision&&preview_==frame&&source_&&destination_&&startMode_
      &&status_&&load_&&add_&&sourceBrowse_&&table_&&model_&&priority_&&downloadLimit_&&uploadLimit_&&sequential_&&editTrackers_&&trackers_&&saveName_&&networkChoice_&&networkRow_&&network_;};
  if(!setNetworkContext()||!current()){return;}
  if(model_&&model_->source!=frame){model_->apply(frame);if(!current()){return;}}
  if(!source_||!destination_||!startMode_||!status_||!load_||!add_||!table_||!model_||!priority_||!downloadLimit_||!uploadLimit_||!sequential_||!editTrackers_||!trackers_||!saveName_){return;}
  sourceBrowse_->setEnabled(!ownedReview_&&!busy_&&!pending());if(!current()){return;}
  source_->setEnabled(!ownedReview_&&!busy_&&!pending());if(!current()||!source_){return;}
  destination_->setEnabled(!busy_&&!committing_);if(!current()||!destination_){return;}
  saveName_->setEnabled(!busy_&&!pending()&&bool(frame));if(!current()){return;}
  saveName_->setPlaceholderText(frame?frame->name:tr("Original torrent name"));if(!current()){return;}
  const bool validName=saveName(saveName_->text());
  table_->setEnabled(!busy_&&!pending());if(!current()||!table_){return;}
  priority_->setEnabled(!busy_&&!pending()&&bool(frame));if(!current()||!priority_){return;}
  startMode_->setEnabled(!ownedReview_&&!busy_&&!pending()&&(!frame||model_->selectedBytes()!=0));if(!current()||!startMode_){return;}
  networkChoice_->setEnabled(!ownedReview_&&!busy_&&!pending()&&frame&&(frame->i2pAvailable||frame->mixedAvailable)&&!frame->i2pOnly);if(!current()){return;}
  sequential_->setEnabled(!busy_&&!pending());if(!current()||!sequential_){return;}
  downloadLimit_->setEnabled(!busy_&&!pending());if(!current()||!downloadLimit_){return;}
  uploadLimit_->setEnabled(!busy_&&!pending());if(!current()||!uploadLimit_){return;}
  const bool canEditTrackers=frame&&frame->trackers.has_value();
  editTrackers_->setEnabled(!busy_&&!pending()&&canEditTrackers);if(!current()||!editTrackers_){return;}
  trackers_->setEnabled(!busy_&&!pending()&&canEditTrackers);if(!current()||!trackers_){return;}
  trackers_->setReadOnly(!canEditTrackers||!editTrackers_->isChecked());if(!current()||!trackers_){return;}
  core::TorrentIntakeTrackerTiers trackerValues;
  const bool validTrackers=!editTrackers_->isChecked()||(canEditTrackers&&trackerDraft(trackers_->toPlainText(),trackerValues));
  load_->setEnabled(!ownedReview_&&session_&&!busy_&&!pending()&&metadataPath(source_->text())&&nextRequest_!=std::numeric_limits<quint64>::max());if(!current()||!load_){return;}
  const bool valid=frame&&model_->source==frame&&frame->source.metadata==source_->text();
  const auto selectedNetwork=requestedNetwork();
  add_->setEnabled(session_&&!busy_&&!pending()&&valid&&selectedNetwork&&validTrackers&&validName&&path(destination_->text()));if(!current()||!add_){return;}
  QString status=failure_;
  if(status.isEmpty()){
    status=!selectedNetwork?tr("Choose an available network for this torrent.")
        :!validName?tr("Enter one safe file or folder name, up to 255 UTF8 bytes.")
        :!validTrackers?tr("Enter valid HTTP, HTTPS or UDP tracker URLs (up to 16 tiers and 64 URLs).")
        :loading_?tr("Loading torrent files…"):committing_?tr("Adding torrent…")
        :!frame?tr("Choose a torrent file."):model_->selectedBytes()==0
        ?tr("No files selected. The torrent will be added stopped.")
        :tr("%1 bytes selected. Existing files are checked before downloading.").arg(model_->selectedBytes());
  }
  if(ownedReview_){status+=tr("\nSearch downloads are added stopped after this review. No download starts automatically.");}
  if(startMode_->currentData().toInt()==static_cast<int>(TorrentIntakeStartMode::VerifySeeding)){status+=tr("\nRequires every real file selected with complete existing linear data at its reviewed destination. Read-only verification never downloads or repairs missing data. Seeding starts only after every piece passes.");}
  if(startMode_->currentData().toInt()==static_cast<int>(TorrentIntakeStartMode::AllocateStopped)||startMode_->currentData().toInt()==static_cast<int>(TorrentIntakeStartMode::AllocatePaused)){status+=tr("\nWrites and synchronizes new zero-filled files without downloading. Requires all real files selected and absent or unchanged full-size linear data. Allocated bytes are not verified pieces.");}
  if(startMode_->currentData().toInt()==static_cast<int>(TorrentIntakeStartMode::VerifySelected)){status+=tr("\nChecks every piece needed by selected files, including skipped-file boundary bytes. Other gaps stay unverified. No data is created, repaired or downloaded.");}
  if(frame&&selectedNetwork&&*selectedNetwork==TorrentIntakeNetwork::I2p){status+=tr("\nI2P supports Queued, Stopped and Paused. Force start, verify-existing and allocation modes are not available.");}
  else if(frame&&(frame->i2pAvailable||frame->mixedAvailable)&&selectedNetwork&&*selectedNetwork==TorrentIntakeNetwork::Public){status+=tr("\nPublic imports support Queued, Stopped, Paused and Forced in this session. Verify-existing and allocation modes are not available.");}
  else if(frame&&selectedNetwork&&*selectedNetwork==TorrentIntakeNetwork::Mixed){status+=tr("\nPublic + I2P uses both networks for this torrent. Queued, Stopped, Paused and Forced are supported. Verify-existing and allocation modes are not available.");}
  if(frame&&!frame->trackers){status+=tr("\nOriginal tracker fields are kept unchanged; this editor cannot represent their format or size.");}
  status_->setText(status.left(4096));
}
void TorrentIntakeDialog::accept() {
  if(!session_||busy_||pending()||!source_||!destination_||!startMode_||!table_||!model_||!preview_||!downloadLimit_||!uploadLimit_||!sequential_||!editTrackers_||!trackers_||!saveName_||!networkChoice_||!networkRow_||!network_
      ||model_->source!=preview_||preview_->source.metadata!=source_->text()||!path(destination_->text())||!saveName(saveName_->text())){return;}
  bool validMode=false;const auto mode=startMode_->currentData().toInt(&validMode);
  const auto selectedNetwork=requestedNetwork();if(!selectedNetwork){return;}
  if(ownedReview_&&(mode!=static_cast<int>(TorrentIntakeStartMode::Stopped)||*selectedNetwork!=TorrentIntakeNetwork::Public)){return;}
  if(!validMode||mode<static_cast<int>(TorrentIntakeStartMode::Queued)||mode>static_cast<int>(TorrentIntakeStartMode::AllocatePaused)){return;}
  if(*selectedNetwork==TorrentIntakeNetwork::I2p&&mode!=static_cast<int>(TorrentIntakeStartMode::Queued)
      &&mode!=static_cast<int>(TorrentIntakeStartMode::Stopped)&&mode!=static_cast<int>(TorrentIntakeStartMode::Paused)){return;}
  if((preview_->i2pAvailable||preview_->mixedAvailable)&&*selectedNetwork!=TorrentIntakeNetwork::I2p&&mode>static_cast<int>(TorrentIntakeStartMode::Forced)){return;}
  const bool selected=model_->selectedBytes()!=0;
  const auto allocation=mode==static_cast<int>(TorrentIntakeStartMode::AllocateStopped)?core::TorrentAllocationMode::Stopped
      :mode==static_cast<int>(TorrentIntakeStartMode::AllocatePaused)?core::TorrentAllocationMode::Paused:core::TorrentAllocationMode::None;
  const bool allocating=allocation!=core::TorrentAllocationMode::None;
  if(allocating){if(!selected){return;}for(std::size_t n=0;n<preview_->files.size();++n){if(!preview_->files[n].padding&&model_->draft[n].skipped){return;}}}
  const bool selectedGoal=mode==static_cast<int>(TorrentIntakeStartMode::VerifySelected);
  const bool verify=mode==static_cast<int>(TorrentIntakeStartMode::VerifySeeding)||selectedGoal;
  if(verify&&!selected){return;}
  if(verify&&!selectedGoal){
    if(!selected){return;}
    for(std::size_t n=0;n<preview_->files.size();++n){
      if(!preview_->files[n].padding&&model_->draft[n].skipped){return;}
    }
  }
  const bool force=selected&&mode==static_cast<int>(TorrentIntakeStartMode::Forced);
  const bool paused=selected&&mode==static_cast<int>(TorrentIntakeStartMode::Paused);
  const bool start=selected&&(force||mode==static_cast<int>(TorrentIntakeStartMode::Queued));
  std::optional<core::TorrentIntakeTrackerTiers> trackers;
  if(editTrackers_->isChecked()){if(!preview_->trackers){return;}trackers.emplace();if(!trackerDraft(trackers_->toPlainText(),*trackers)){return;}}
  std::optional<QString> name;if(!saveName_->text().isEmpty()){name=saveName_->text();}
  TorrentIntakeSubmission submission{session_,request_.request,preview_->revision,destination_->text(),start,model_->draft,
      {static_cast<std::int64_t>(downloadLimit_->value())*1024,static_cast<std::int64_t>(uploadLimit_->value())*1024},sequential_->isChecked(),force,paused,std::move(trackers),std::move(name),verify,model_->targetDraft(),selectedGoal?core::ExistingVerificationGoal::SelectedFiles:core::ExistingVerificationGoal::FullTorrent,preview_->decoderShowAll,allocation,*selectedNetwork};
  committing_=true;failure_.clear();++revision_;schedule();emit submitted(std::move(submission));
}
void TorrentIntakeDialog::reject() {
  if(committing_){return;}
  const auto cancelled=request_;const bool cancel=loading_;loading_=false;request_={};preview_.reset();++revision_;
  QPointer<TorrentIntakeDialog> guard(this);
  if(cancel){emit previewCancelled(cancelled);}
  if(guard){QDialog::reject();}
}
} // namespace biglybtc::ui
