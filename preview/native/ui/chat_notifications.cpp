// SPDX-License-Identifier: GPL-2.0-or-later
#include "chat_notifications.hpp"
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QTemporaryFile>
#include <QVBoxLayout>
#ifdef Q_OS_WIN
#include <windows.h>
#include <mmsystem.h>
#endif
// Qt resource initialisers must be invoked outside a C++ namespace.
static void initialiseChatNotificationResources(){Q_INIT_RESOURCE(chat_notifications);}
namespace biglybtc::ui {
namespace {
void resources(){static const bool ready=[](){initialiseChatNotificationResources();return true;}();(void)ready;}
#ifdef Q_OS_WIN
QPointer<ChatNotificationSound> windowsSound;
#endif
}
QIcon chatNotificationIcon(services::msgsync::ChatNotificationIcon state,bool dark){
 resources();QString name;
 switch(state){case services::msgsync::ChatNotificationIcon::Idle:name="gray";break;case services::msgsync::ChatNotificationIcon::Message:name="green";break;case services::msgsync::ChatNotificationIcon::Mention:name="red";break;case services::msgsync::ChatNotificationIcon::Dim:name="gray_text";break;}
 return QIcon(QStringLiteral(":/biglybtc/chat/dchat_%1%2.png").arg(name,dark?QStringLiteral("-dark"):QString{}));
}
QByteArray defaultChatNotificationSound(){resources();QFile file(QStringLiteral(":/biglybtc/chat/notification.wav"));if(!file.open(QIODevice::ReadOnly)){return {};}return file.readAll();}
QString selectedChatNotificationSound(QString file){
 // GeneralUtils.playSound uses String.trim(), not Unicode whitespace trimming.
 while(!file.isEmpty()&&file.front().unicode()<=32){file.remove(0,1);}
 while(!file.isEmpty()&&file.back().unicode()<=32){file.chop(1);}
 if(file.isEmpty()||file.startsWith(u'<')||file.startsWith(QStringLiteral(":/"))||file.contains(QChar(0))){return {};}
 const QFileInfo selected(file);
 return selected.exists()?selected.absoluteFilePath():QString{};
}
ChatNotificationDialog::ChatNotificationDialog(const ChatNotificationSettings& value,QWidget* parent):QDialog(parent),sound_(new QCheckBox(tr("Play notification sound"),this)),flash_(new QCheckBox(tr("Flash the message indicator"),this)),file_(new QLineEdit(QString::fromUtf8(value.soundFile.data(),qsizetype(value.soundFile.size())),this)){
 setObjectName(QStringLiteral("chat-notification-settings"));setWindowTitle(tr("Chat notifications"));setMinimumWidth(460);setWindowModality(Qt::WindowModal);setAttribute(Qt::WA_DeleteOnClose);
 sound_->setObjectName(QStringLiteral("chat-notification-sound"));flash_->setObjectName(QStringLiteral("chat-notification-flash"));file_->setObjectName(QStringLiteral("chat-notification-file"));file_->setMaxLength(16384);file_->setPlaceholderText(tr("Default sound"));sound_->setChecked(value.soundEnabled);sound_->setToolTip(tr("Plays once when a room gains unread messages; further messages in that unread room do not repeat it."));flash_->setChecked(value.flashEnabled);originalFile_=value.soundFile;initialFileText_=file_->text();
 auto* layout=new QVBoxLayout(this);layout->addWidget(sound_);layout->addWidget(flash_);auto* row=new QHBoxLayout;row->addWidget(file_,1);auto* browse=new QPushButton(tr("Browse…"),this);row->addWidget(browse);auto* restore=new QPushButton(tr("Default"),this);row->addWidget(restore);layout->addLayout(row);
 auto* test=new QPushButton(tr("Test sound"),this);test->setObjectName(QStringLiteral("chat-notification-test"));layout->addWidget(test);
 auto* buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,this);layout->addWidget(buttons);connect(buttons,&QDialogButtonBox::accepted,this,&QDialog::accept);connect(buttons,&QDialogButtonBox::rejected,this,&QDialog::reject);
 connect(restore,&QPushButton::clicked,file_,&QLineEdit::clear);connect(browse,&QPushButton::clicked,this,[this]{const auto path=QFileDialog::getOpenFileName(this,tr("Notification sound"),file_->text(),tr("Audio files (*.wav *.aiff *.aif *.au);;All files (*)"));if(!path.isEmpty()){file_->setText(path);}});
 connect(test,&QPushButton::clicked,this,[this]{emit testSoundRequested(file_->text());});
}
ChatNotificationSettings ChatNotificationDialog::settings()const{return {sound_->isChecked(),flash_->isChecked(),file_->text()==initialFileText_?originalFile_:file_->text().toUtf8().toStdString()};}
ChatNotificationSound::ChatNotificationSound(QObject* parent,QString helper):QObject(parent),helper_(std::move(helper)){}
ChatNotificationSound::~ChatNotificationSound(){
 for(auto [process,cancelled]:processes_){(void)cancelled;process->disconnect(this);}
 stop();
}
bool ChatNotificationSound::playing()const noexcept {
#ifdef Q_OS_WIN
 if (windowsSound==this) { return true; }
#endif
 return !processes_.empty();
}
void ChatNotificationSound::stop(){
#ifdef Q_OS_WIN
 if (windowsSound==this) {
  PlaySoundW(nullptr,nullptr,0);
  windowsSound.clear();
 }
#endif
 for(auto& [process,cancelled]:processes_){cancelled=true;process->kill();}
}
bool ChatNotificationSound::play(QString file) { return playWithStream(std::move(file),QStringLiteral("Chat notification")); }
bool ChatNotificationSound::playDownload(QString file) { return playWithStream(std::move(file),QStringLiteral("Download notification")); }
bool ChatNotificationSound::playWithStream(QString file,QString streamName){
 if(processes_.size()>=8){return false;}
 const auto selected=selectedChatNotificationSound(std::move(file));
#ifdef Q_OS_WIN
 if (helper_.isEmpty()) {
  // WinMM can retain this memory until the asynchronous clip ends.
  static const QByteArray bundled=defaultChatNotificationSound();
  const bool useDefault=selected.isEmpty();
  if (useDefault&&bundled.isEmpty()) { emit failed(tr("The default notification sound is unavailable"));return false; }
  const auto* source=useDefault?reinterpret_cast<LPCWSTR>(bundled.constData()):reinterpret_cast<LPCWSTR>(selected.utf16());
  if (!PlaySoundW(source,nullptr,SND_ASYNC|SND_NODEFAULT|(useDefault?SND_MEMORY:SND_FILENAME))) {
   emit failed(tr("The WAV notification sound could not be started"));
   return false;
  }
  windowsSound=this;
  return true;
 }
#endif
 auto helper=helper_.isEmpty()?QStringLiteral("/usr/bin/paplay"):helper_;
 bool macPlayback=false;
#ifdef Q_OS_MACOS
 if (helper_.isEmpty()) { helper=QStringLiteral("/usr/bin/afplay");macPlayback=true; }
#endif
 if(!QFileInfo(helper).isExecutable()){emit failed(tr("The notification audio player is unavailable"));return false;}
 auto data=selected.isEmpty()?defaultChatNotificationSound():QByteArray{};
 if(selected.isEmpty()&&data.isEmpty()){emit failed(tr("The default notification sound is unavailable"));return false;}
 auto* child=new QProcess(this);processes_.emplace(child,false);
#ifdef Q_OS_UNIX
 // In particular, never pass the running-image manifest lock to a sound
 // process, so it cannot retain that image after Native has exited.
 child->setUnixProcessParameters(QProcess::UnixProcessFlag::CloseFileDescriptors);
#endif
 QStringList args={QStringLiteral("--client-name=BiglyBTC"),QStringLiteral("--stream-name=")+streamName};
 if(selected.isEmpty()){args+=QStringLiteral("--file-format=wav");}else{args+=QStringLiteral("--");args+=selected;}
 if (macPlayback) {
  auto path=selected;
  if (selected.isEmpty()) {
   auto* bundle=new QTemporaryFile(QDir::temp().filePath(QStringLiteral("biglybtc-notification-XXXXXX.wav")),child);
   if (!bundle->open()||bundle->write(data)!=data.size()||!bundle->flush()) {
    processes_.erase(child);delete child;
    emit failed(tr("The default notification sound could not be prepared"));
    return false;
   }
   path=bundle->fileName();
   bundle->close();
   data.clear();
  }
  args={std::move(path)};
 }
 const auto finish=[this,child](bool ok,QString error){
  const auto found=processes_.find(child);if(found==processes_.end()){return;}const bool cancelled=found->second;processes_.erase(found);child->setParent(nullptr);child->deleteLater();QPointer<ChatNotificationSound> guard(this);
  if(!ok&&!cancelled){emit failed(std::move(error));if(!guard){return;}}emit completed(ok&&!cancelled);
 };
 connect(child,&QProcess::started,this,[this,child,data]{const auto found=processes_.find(child);if(found==processes_.end()){return;}if(found->second){child->kill();return;}if(!data.isEmpty()){child->write(data);}child->closeWriteChannel();});
 connect(child,&QProcess::readyReadStandardOutput,child,[child]{child->readAllStandardOutput();});connect(child,&QProcess::readyReadStandardError,child,[child]{child->readAllStandardError();});
 connect(child,qOverload<int,QProcess::ExitStatus>(&QProcess::finished),this,[finish](int code,QProcess::ExitStatus state){finish(state==QProcess::NormalExit&&code==0,tr("Notification sound could not be played"));});
 connect(child,&QProcess::errorOccurred,this,[finish](QProcess::ProcessError error){if(error==QProcess::FailedToStart){finish(false,tr("Notification sound could not be started"));}});
 child->start(helper,args,QIODevice::ReadWrite);return true;
}
}
