// SPDX-License-Identifier: GPL-2.0-or-later
#include "local_rpc_service.hpp"
#include "local_tunnel.hpp"

#include <QJsonDocument>
#include <algorithm>

namespace biglybtc::app {
namespace {
namespace rpc = plugins::rpc;
constexpr std::string_view EnabledKey = "Plugin.default.pairing.enable";
constexpr std::string_view SrpEnabledKey = "Plugin.default.pairing.srp.enable";
constexpr std::string_view AccessCodeKey = "pairing.accesscode";
constexpr std::string_view SaltKey = "core.crypto.srp.def.salt";
constexpr std::string_view VerifierKey = "core.crypto.srp.def.verifier";

struct PairingSettings {
  bool enabled = false, srp = false;
  QByteArray accessCode;
  std::optional<pairing::TunnelCredentials> tunnel;
};

std::optional<PairingSettings> readPairing(const core::Document& document) {
  for (const auto key : {EnabledKey, SrpEnabledKey, AccessCodeKey, SaltKey, VerifierKey}) {
    int count = 0;
    const auto& children = document.root().children;
    for (std::size_t index = 0; index + 1 < children.size(); index += 2) {
      if (children[index].bytes == key && ++count > 1) { return {}; }
    }
  }
  const auto flag = [&](std::string_view key) -> std::optional<bool> {
    const auto* value = document.find(key);
    if (!value) { return false; }
    if (value->type != core::Node::Type::Integer || (value->integer != 0 && value->integer != 1)) { return {}; }
    return value->integer == 1;
  };
  const auto code = document.find(AccessCodeKey);
  const auto enabled = flag(EnabledKey), srp = flag(SrpEnabledKey);
  if (!enabled || !srp) { return {}; }
  PairingSettings result{.enabled = *enabled, .srp = *srp, .accessCode = {}, .tunnel = {}};
  if (code && code->type == core::Node::Type::Bytes && code->bytes.size() <= 32 &&
      std::ranges::all_of(code->bytes, [](char character) {
        return (character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9');
      })) {
    result.accessCode = QByteArray(code->bytes.data(), code->bytes.size());
  }
  const auto* salt = document.find(SaltKey);
  const auto* verifier = document.find(VerifierKey);
  pairing::SrpCredentials credentials{};
  if (result.enabled && result.srp && !result.accessCode.isEmpty() && salt && verifier &&
      salt->type == core::Node::Type::Bytes && verifier->type == core::Node::Type::Bytes &&
      salt->bytes.size() == credentials.salt.size()) {
    const std::span number(reinterpret_cast<const unsigned char*>(verifier->bytes.data()), verifier->bytes.size());
    if (pairing::validSrpVerifier(number)) {
      std::ranges::copy(salt->bytes, credentials.salt.begin());
      credentials.verifier.assign(number.begin(), number.end());
      result.tunnel = pairing::TunnelCredentials{result.accessCode, std::move(credentials)};
    }
  }
  return result;
}

std::unexpected<rpc::Failure> pairingError(QString message) {
  return std::unexpected(rpc::Failure{rpc::Failure::Kind::Textual, std::move(message), {}});
}

std::string bencodeBytes(std::span<const unsigned char> bytes) {
  return std::to_string(bytes.size()) + ':' +
      std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}
} // namespace

rpc::DispatchResult LocalRpcService::pairingSettings(const rpc::Call& call) {
  const auto command = call.arguments.value(QStringLiteral("cmd")).toString();
  const auto access = lease_.sourceAccess(command != u"status");
  auto file = access ? authorizedSettings() : std::nullopt;
  if (!file) { return std::unexpected(rpc::Failure{rpc::Failure::Kind::Permission, {}, {}}); }
  auto current = readPairing(file->document());
  if (!current) { return pairingError(QStringLiteral("The original pairing settings are unavailable.")); }

  if (command == u"status") {
    QJsonObject result{{QStringLiteral("enabled"), current->enabled},
        {QStringLiteral("srp_enabled"), current->srp},
        {QStringLiteral("status"), current->enabled ? QStringLiteral("Local pairing")
                                                    : QStringLiteral("Disabled")}};
    if (current->enabled) { result.insert(QStringLiteral("access_code"), QString::fromLatin1(current->accessCode)); }
    if (current->srp) {
      result.insert(QStringLiteral("srp_status"), current->tunnel ? QStringLiteral("Local tunnel ready")
          : QStringLiteral("Local tunnel unavailable"));
    }
    return result;
  }

  const bool configureSrp = command == u"set-srp-enabled";
  if (!configureSrp && command != u"set-enabled") {
    return pairingError(command.isEmpty() ? QStringLiteral("cmd missing") : QStringLiteral("Unknown pairing command."));
  }
  const auto enabled = call.arguments.value(QStringLiteral("enabled"));
  if (!enabled.isBool()) { return pairingError(QStringLiteral("Supply the pairing enabled boolean.")); }
  const auto value = enabled.toBool();
  if (value == (configureSrp ? current->srp : current->enabled)) { return QJsonObject{}; }
  auto& document = file->document();
  if (configureSrp && value) {
    const auto password = call.arguments.value(QStringLiteral("password")).toString().toUtf8();
    if (password.isEmpty()) { return pairingError(QStringLiteral("Password required when enabling SRP")); }
    const auto credentials = pairing::createSrpCredentials(std::string_view(password.constData(), password.size()));
    if (!credentials || !document.replaceValue(SaltKey, bencodeBytes(credentials->salt)) ||
        !document.replaceValue(VerifierKey, bencodeBytes(credentials->verifier))) {
      return pairingError(QStringLiteral("The pairing verifier could not be prepared."));
    }
  }
  if (!document.replaceValue(configureSrp ? SrpEnabledKey : EnabledKey, value ? "i1e" : "i0e") || !file->save(lease_)) {
    return pairingError(QStringLiteral("The original pairing settings could not be saved."));
  }
  if (pairingTunnel_) { pairingTunnel_->configure(std::nullopt); }
  return QJsonObject{};
}

rpc::PairedReply LocalRpcService::pairingRequest(QByteArrayView method, QByteArrayView target, QByteArrayView body) {
  std::optional<PairingSettings> current;
  {
    const auto access = lease_.sourceAccess();
    const auto file = access ? authorizedSettings() : std::nullopt;
    if (!file) {
      if (pairingTunnel_) { pairingTunnel_->configure(std::nullopt); }
      return {403};
    }
    current = readPairing(file->document());
  }
  if (!pairingTunnel_) { pairingTunnel_ = std::make_unique<pairing::LocalTunnel>(); }
  pairingTunnel_->configure(current ? std::move(current->tunnel) : std::nullopt);
  auto result = pairingTunnel_->request(method, target, body, port(), std::chrono::steady_clock::now(),
      [this](QByteArrayView message) -> pairing::TunnelReply {
        constexpr qsizetype maximumReply = 1024 * 1024 - 64;
        const auto json = QJsonDocument::fromJson(message.toByteArray());
        if (!json.isObject()) { return {400}; }
        rpc::ReplyCommit commit;
        const auto response = rpc::process(json.object(), [this](const rpc::Call& call) { return dispatch(call); },
            maximumReply, &commit);
        if (!response) { return {response.error() == rpc::OuterError::Permission ? 403 : 400}; }
        auto encoded = QJsonDocument(*response).toJson(QJsonDocument::Compact);
        if (encoded.size() > maximumReply) { return {503}; }
        return {200, std::move(encoded), false, std::move(commit)};
      });
  return {result.status, std::move(result.body), result.encrypted, std::move(result.commit)};
}

} // namespace biglybtc::app
