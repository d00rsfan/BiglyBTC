// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "biglybtc/bencode.hpp"

#include <QHostAddress>
#include <QUrl>
#include <expected>
#include <optional>
#include <string_view>

namespace biglybtc::search {

struct I2pHttpProxy {
  QHostAddress address;
  quint16 port;
  bool operator==(const I2pHttpProxy&) const = default;
};

inline bool usesLocalI2pHttpProxy(const std::optional<I2pHttpProxy>& proxy) {
  return proxy && proxy->address.isLoopback();
}

inline bool acceptsPublicProxySettings(const core::Node& config,
    const std::optional<I2pHttpProxy>& proxy) {
  const bool localI2p=usesLocalI2pHttpProxy(proxy);
  for(const auto* key:{"Enable.Proxy","Enable.SOCKS","Proxy.Data.Enable"}){
    if(const auto* value=config.find(key);value&&(value->type!=core::Node::Type::Integer
        ||(value->integer!=0&&!(localI2p&&value->integer==1)))){
      return false;
    }
  }
  return true;
}

inline std::string_view webRequestUrl(std::string_view savedUrl) {
  if (savedUrl.starts_with("i2p:")) { savedUrl.remove_prefix(4); }
  return savedUrl;
}

inline bool isI2pWebHost(const QString& host) {
  return host.endsWith(QStringLiteral(".i2p"),Qt::CaseInsensitive);
}

inline bool requestsI2pHttp(std::string_view savedUrl,const QUrl& url) {
  return savedUrl.starts_with("i2p:")||isI2pWebHost(url.host());
}

inline bool sameWebOrigin(const QUrl& first,const QUrl& second) {
  const auto defaultPort=first.scheme()==QStringLiteral("https")?443:80;
  return first.scheme()==second.scheme()&&first.host()==second.host()&&first.port(defaultPort)==second.port(defaultPort);
}

// The I2P helper exposes the router's configured HTTP endpoint. These values
// come from the same held configuration snapshot as the selected engine.
enum class I2pHttpProxyError { Unavailable };

inline std::expected<std::optional<I2pHttpProxy>,I2pHttpProxyError> savedI2pHttpProxy(
    const core::Node& config,std::string_view savedUrl) {
  const auto number=[&](std::string_view key,std::int64_t fallback) {
    const auto* value=config.find(key);
    return value?(value->type==core::Node::Type::Integer?value->integer:-1):fallback;
  };
  const auto raw=webRequestUrl(savedUrl);
  const auto url=QUrl::fromEncoded(QByteArray(raw.data(),static_cast<qsizetype>(raw.size())),QUrl::StrictMode);
  const auto mode=number("metasearch.config.proxy.type",0);
  const auto legacy=number("metasearch.config.proxy.enable",0);
  if (mode<0||mode>2||legacy<0||legacy>1) { return std::unexpected(I2pHttpProxyError::Unavailable); }
  if (!requestsI2pHttp(savedUrl,url)&&!(mode==2&&!legacy)) {
    if (mode||legacy) { return std::unexpected(I2pHttpProxyError::Unavailable); }
    return std::nullopt;
  }
  // Match AEPluginProxyHandler's preference for a configured SOCKS proxy.
  if(number("Enable.Proxy",0)==1&&number("Enable.SOCKS",0)==1
      &&number("Proxy.SOCKS.disable.plugin.proxies",1)!=0){
    const auto* host=config.find("Proxy.Host");
    const auto* port=config.find("Proxy.Port");
    const auto text=[](const core::Node* value){
      if(!value||value->type!=core::Node::Type::Bytes){return QString{};}
      return QString::fromUtf8(value->bytes.data(),static_cast<qsizetype>(value->bytes.size())).trimmed();
    };
    if(!text(host).isEmpty()&&text(port).toUShort()){
      return std::unexpected(I2pHttpProxyError::Unavailable);
    }
  }
  if (number("PluginInfo.azneti2phelper.enabled",1)!=1||
      number("Plugin.azneti2phelper.enable",1)!=1||
      number("Plugin.azneti2phelper.azi2phelper.httpproxy.enable",0)!=1) {
    return std::unexpected(I2pHttpProxyError::Unavailable);
  }
  const auto external=number("Plugin.azneti2phelper.azi2phelper.use.ext",0);
  if (external!=0&&external!=1) { return std::unexpected(I2pHttpProxyError::Unavailable); }
  auto port=number(external?"Plugin.azneti2phelper.azi2phelper.httpproxy.external.port":
      "Plugin.azneti2phelper.azi2phelper.httpproxy.port",external?4444:0);
  if (!external&&!port) { port=number("Plugin.azneti2phelper.azi2phelper.httpproxy.port.auto",0); }
  if (port<=0||port>65535) { return std::unexpected(I2pHttpProxyError::Unavailable); }
  QHostAddress address(QHostAddress::LocalHost);
  if (const auto* host=config.find("Plugin.azneti2phelper.azi2phelper.use.ext.host");external&&host) {
    if (host->type!=core::Node::Type::Bytes||host->bytes.empty()||host->bytes.size()>64) {
      return std::unexpected(I2pHttpProxyError::Unavailable);
    }
    const auto name=QString::fromUtf8(host->bytes.data(),static_cast<qsizetype>(host->bytes.size())).trimmed();
    if (name.compare(QStringLiteral("localhost"),Qt::CaseInsensitive)!=0&&!address.setAddress(name)) {
      return std::unexpected(I2pHttpProxyError::Unavailable);
    }
  }
  if (address.isNull()||address==QHostAddress::AnyIPv4||address==QHostAddress::AnyIPv6||
      address==QHostAddress::Broadcast||address.isMulticast()||!address.scopeId().isEmpty()) {
    return std::unexpected(I2pHttpProxyError::Unavailable);
  }
  return std::optional{I2pHttpProxy{address,static_cast<quint16>(port)}};
}

} // namespace biglybtc::search
