SubscriptionsPage* LibraryWindow::subscriptionsPage()const{return subscriptionsPage_.data();}
bool LibraryWindow::onSubscriptionsPage()const{return subscriptionsPage_&&mainTabs_->currentWidget()==subscriptionsPage_.data();}
void LibraryWindow::showSubscriptions(){
  if(closing_||busy_||!columnSession_){return;}QPointer<LibraryWindow> guard(this);
  if(!subscriptionsPage_){const auto id=reserveRssUiIdentity();if(!id){setMessage(tr("View identities are exhausted"));return;}subscriptionsPage_=new SubscriptionsPage(mainTabs_);const QPointer<SubscriptionsPage> page=subscriptionsPage_;page->beginSession(columnSession_,id);
    connect(page,&SubscriptionsPage::catalogRequested,this,[this,page](SubscriptionCatalogKey key){if(!page||page!=subscriptionsPage_||closing_||busy_||key.session!=columnSession_){return;}key.request=reserveRssUiIdentity();if(!key.request){page->refuseCatalog(key);return;}QPointer<LibraryWindow> alive(this);page->setCatalogPending(key);if(alive&&page&&page==subscriptionsPage_){emit subscriptionCatalogRequested(key);}});
    connect(page,&SubscriptionsPage::commandRequested,this,[this,page](SubscriptionCommand command){if(!page||page!=subscriptionsPage_||closing_||busy_||command.key.session!=columnSession_||(offlinePreview_&&command.key.action!=SubscriptionAction::ReadResults)){if(command.receiver){command.receiver->request_stop();}if(page){page->refuseCommand(command);}return;}command.key.request=reserveRssUiIdentity();if(!command.key.request){if(command.receiver){command.receiver->request_stop();}page->refuseCommand(command);return;}QPointer<LibraryWindow> alive(this);page->setPending(command);if(alive&&page&&page==subscriptionsPage_){emit subscriptionCommandRequested(std::move(command));}});
    connect(page,&SubscriptionsPage::cancelRequested,this,[this](SubscriptionCommandKey key){emit subscriptionCancelRequested(std::move(key));});mainTabs_->addTab(page,tr("Subscriptions"));if(!guard){return;}
  }
  const QPointer<SubscriptionsPage> page=subscriptionsPage_;if(page->session()!=columnSession_||!page->page()){const auto id=reserveRssUiIdentity();if(!id){setMessage(tr("View identities are exhausted"));return;}page->beginSession(columnSession_,id);if(!guard||!page||page!=subscriptionsPage_){return;}}
  page->setAvailable(!busy_&&!closing_,offlinePreview_);if(!guard||!page){return;}mainTabs_->setCurrentWidget(page);if(guard&&page&&page==subscriptionsPage_&&page->session()==columnSession_){page->refresh();}
}
void LibraryWindow::setSubscriptionCatalog(SubscriptionCatalogPresentation packet){if(packet&&subscriptionsPage_&&!closing_&&packet->key.session==columnSession_){subscriptionsPage_->setCatalog(std::move(packet));}}
void LibraryWindow::setSubscriptionResult(SubscriptionPresentation packet){if(packet&&subscriptionsPage_&&!closing_&&packet->key.session==columnSession_){subscriptionsPage_->setResult(std::move(packet));}}
void LibraryWindow::rejectSubscriptionCatalog(SubscriptionCatalogKey key){if(subscriptionsPage_){subscriptionsPage_->refuseCatalog(key);}}
void LibraryWindow::rejectSubscriptionCommand(const SubscriptionCommand& command){if(subscriptionsPage_){subscriptionsPage_->refuseCommand(command);}}
void LibraryWindow::subscriptionHistoryChanged(quint64 session){if(!closing_&&!busy_&&session==columnSession_&&subscriptionsPage_){subscriptionsPage_->refresh();}}

std::optional<Target> LibraryWindow::subscriptionDiscoveryTarget() const {
  if (busy_||closing_||offlinePreview_||updating_||!columnSession_) { return {}; }
  const auto targets=selectedDownloadTargets();
  if (!targets||targets->size()!=1||!model_->canFindSubscriptions(targets->front())
      ||(contextOpen_&&(contextSession_!=columnSession_||!contextTarget_||contextTarget_->hash!=targets->front().hash))) {
    return {};
  }
  return targets->front();
}

void LibraryWindow::showSubscriptionDiscovery() {
  if (subscriptionDiscovery_&&subscriptionDiscovery_->dialog) {
    subscriptionDiscovery_->dialog->raise();
    return;
  }
  const auto target=subscriptionDiscoveryTarget();
  if (!target) { return; }
  const auto request=reserveRssUiIdentity();
  if (!request) { return; }
  const SubscriptionDiscoveryKey key{columnSession_,request};
  auto receiver=std::make_shared<std::stop_source>();
  auto* dialog=new QDialog(this);
  dialog->setObjectName(QStringLiteral("i2p-subscription-discovery"));
  dialog->setWindowTitle(tr("Find I2P Subscriptions"));
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->resize(460,300);
  auto* layout=new QVBoxLayout(dialog);
  auto* status=new QLabel(tr("Looking up subscriptions over I2P…"),dialog);
  status->setObjectName(QStringLiteral("i2p-subscription-search-status"));
  status->setTextFormat(Qt::PlainText);
  status->setWordWrap(true);
  layout->addWidget(status);
  auto* choices=new QListWidget(dialog);
  choices->setObjectName(QStringLiteral("i2p-subscription-matches"));
  choices->setAccessibleName(tr("Discovered subscriptions"));
  layout->addWidget(choices);
  auto* buttons=new QDialogButtonBox(QDialogButtonBox::Close,dialog);
  auto* subscribe=buttons->addButton(tr("Subscribe"),QDialogButtonBox::ActionRole);
  subscribe->setObjectName(QStringLiteral("i2p-subscribe-discovered"));
  subscribe->setEnabled(false);
  layout->addWidget(buttons);
  subscriptionDiscovery_=SubscriptionDiscoveryView{key,receiver,dialog,choices,status,subscribe};
  connect(buttons,&QDialogButtonBox::rejected,dialog,&QDialog::reject);
  connect(dialog,&QDialog::finished,this,[this,key,receiver] {
    receiver->request_stop();
    if (subscriptionDiscovery_&&subscriptionDiscovery_->key==key) { subscriptionDiscovery_.reset(); }
  });
  connect(choices,&QListWidget::currentItemChanged,this,&LibraryWindow::updateSubscriptionDiscoveryButton);
  connect(subscribe,&QPushButton::clicked,this,[this,key] {
    if (!subscriptionDiscovery_||subscriptionDiscovery_->key!=key||!subscriptionDiscovery_->finished
        ||subscriptionDiscovery_->pending||columnSession_!=key.session||closing_) { return; }
    const auto* item=subscriptionDiscovery_->choices->currentItem();
    if (!item||item->data(Qt::UserRole+1).toBool()) { return; }
    const auto sid=item->data(Qt::UserRole).toByteArray();
    if (sid.size()!=10) { return; }
    subscriptionDiscovery_->pending=true;
    subscriptionDiscovery_->status->setText(tr("Saving subscription…"));
    updateSubscriptionDiscoveryButton();
    emit subscribeToDiscoveryRequested(key,sid);
  });
  dialog->show();
  emit subscriptionDiscoveryRequested({key,target->hash,std::move(receiver)});
}

void LibraryWindow::closeSubscriptionDiscovery() {
  if (!subscriptionDiscovery_) { return; }
  const auto dialog=subscriptionDiscovery_->dialog;
  subscriptionDiscovery_->receiver->request_stop();
  subscriptionDiscovery_.reset();
  if (dialog) { dialog->reject(); }
}

void LibraryWindow::updateSubscriptionDiscoveryButton() {
  if (!subscriptionDiscovery_||!subscriptionDiscovery_->dialog) { return; }
  auto& current=*subscriptionDiscovery_;
  const auto* selected=current.choices->currentItem();
  current.subscribe->setEnabled(current.finished&&!current.pending&&selected&&!selected->data(Qt::UserRole+1).toBool());
}

void LibraryWindow::setSubscriptionDiscovery(SubscriptionDiscoveryPresentation result) {
  if (!result||!subscriptionDiscovery_||!subscriptionDiscovery_->dialog||
      result->key!=subscriptionDiscovery_->key||result->key.session!=columnSession_||closing_) { return; }
  auto& current=*subscriptionDiscovery_;
  const auto* chosen=current.choices->currentItem();
  const auto selected=chosen?chosen->data(Qt::UserRole).toByteArray():QByteArray{};
  current.finished=result->finished;
  current.pending=false;
  {
    const QSignalBlocker blocked(current.choices);
    current.choices->clear();
    int selection=0;
    for (const auto& row:result->rows) {
      if (row.sid.size()!=10) { continue; }
      auto* item=new QListWidgetItem(row.subscribed?tr("%1 (Subscribed)").arg(row.name):row.name,current.choices);
      item->setData(Qt::UserRole,row.sid);
      item->setData(Qt::UserRole+1,row.subscribed);
      if (row.sid==selected) { selection=current.choices->count()-1; }
    }
    if (current.choices->count()) { current.choices->setCurrentRow(selection); }
  }
  current.status->setText(result->status.left(512));
  updateSubscriptionDiscoveryButton();
}

void LibraryWindow::refuseSubscriptionDiscovery(SubscriptionDiscoveryKey key) {
  if (!subscriptionDiscovery_||!subscriptionDiscovery_->dialog||subscriptionDiscovery_->key!=key) { return; }
  subscriptionDiscovery_->finished=true;
  subscriptionDiscovery_->pending=false;
  subscriptionDiscovery_->status->setText(tr("The subscription operation could not start."));
  updateSubscriptionDiscoveryButton();
}
