// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "rpc_contract.hpp"

#include <QByteArrayView>
#include <QTcpServer>
#include <set>

namespace biglybtc::plugins::rpc {

struct HttpCredentials {
  static std::optional<HttpCredentials> fromBasic(QByteArrayView user, QByteArrayView password);
  static std::optional<HttpCredentials> fromOriginal(QByteArrayView user, QByteArrayView sha1);
  bool valid() const;
  bool matches(QByteArrayView decodedBasic) const;

private:
  QByteArray digest_;
  QByteArray originalUser_;
};

struct PairedReply {
  int status;
  QByteArray body{};
  bool encrypted = false;
  ReplyCommit commit{};
};
using PairingHandler = std::function<PairedReply(QByteArrayView method, QByteArrayView target, QByteArrayView body)>;
struct LocalGetReply {
  int status;
  QByteArray body{};
  bool json = false;
  ReplyCommit commit{};
};
using LocalGetHandler = std::function<LocalGetReply(QByteArrayView target)>;

// Optional one-request loopback transport. The host owns RPC dispatch and the
// supplied credentials. Incoming tunnel and session headers grant no trust.
class LocalRpcHttpServer final : public QObject {
public:
  explicit LocalRpcHttpServer(QObject* parent = nullptr);
  ~LocalRpcHttpServer() override;
  bool start(quint16 port, HttpCredentials, Dispatcher, PairingHandler = {});
  bool startLocalGet(quint16 port, LocalGetHandler);
  void stop();
  quint16 port() const { return listener_.serverPort(); }

private:
  class Connection;
  void accept();
  QTcpServer listener_;
  HttpCredentials credentials_;
  QByteArray session_;
  Dispatcher dispatch_;
  PairingHandler pairing_;
  LocalGetHandler get_;
  std::set<Connection*> open_;
};

} // namespace biglybtc::plugins::rpc
