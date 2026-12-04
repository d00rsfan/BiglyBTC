// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "profile.hpp"
#include "saved_subscription_service.hpp"

#include <QByteArray>
#include <QEventLoop>
#include <QPointer>
#include <stop_token>
#include <vector>
#include <QTcpServer>

namespace biglybtc::app {

struct LocalRssSettings;

class LocalRssPublisher final {
public:
  using Subscriptions = std::function<search::SavedSubscriptionService&()>;

  LocalRssPublisher(const storage::ProfileLease&, std::uint64_t session, Subscriptions);
  bool start(quint16 port);
  quint16 port() const { return server_.serverPort(); }
  void poll(const LocalRssSettings&,std::stop_token);

private:
  struct Reply {
    QByteArray status;
    QByteArray type;
    QByteArray body;
  };
  void pruneSockets();
  void accept();
  bool handle(QTcpSocket&,const LocalRssSettings&,std::stop_token);
  Reply get(QByteArrayView target,const LocalRssSettings&,std::stop_token);
  Reply getLibraryFeed(QByteArrayView target,bool tags,const LocalRssSettings&,std::stop_token);
  Reply getTagAsset(QByteArrayView hash,bool thumbnail,const LocalRssSettings&,std::stop_token);

  const storage::ProfileLease& lease_;
  std::uint64_t session_;
  Subscriptions subscriptions_;
  QEventLoop loop_;
  QTcpServer server_;
  std::vector<QPointer<QTcpSocket>> sockets_;
};

struct LocalRssSettings {
  bool enabled = false;
  bool subscriptionFeeds = false;
  bool tagFeeds = true;
  bool lowNoise = true;
  quint16 port = 6905;
};

std::expected<LocalRssSettings, storage::Error> readLocalRssSettings(const storage::ProfileLease&);

} // namespace biglybtc::app
