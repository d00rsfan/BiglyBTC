// SPDX-License-Identifier: GPL-2.0-or-later
namespace {
struct TorrentConfigParameter {
  const char* key;
  const char* label;
};

constexpr std::array torrentConfigParameters{
    TorrentConfigParameter{startStopped, QT_TRANSLATE_NOOP("LocalRpcConfiguration", "By default add new torrents in a stopped state")},
    TorrentConfigParameter{autoPauseStopped, QT_TRANSLATE_NOOP("LocalRpcConfiguration", "When a torrent is added in a stopped state automatically pause it")}};

QString configLabel(const char* label) {
  return QCoreApplication::translate("LocalRpcConfiguration", label);
}

QJsonObject torrentConfigParameter(const core::Document& document, const TorrentConfigParameter& parameter) {
  const auto value = originalInteger(document, parameter.key, 0);
  QJsonObject row{{QStringLiteral("type"), QStringLiteral("Boolean")},
      {QStringLiteral("key"), QString::fromLatin1(parameter.key)},
      {QStringLiteral("label"), configLabel(parameter.label)},
      {QStringLiteral("enabled"), value.has_value()},
      {QStringLiteral("set"), document.find(parameter.key) != nullptr}};
  if (value) { row.insert(QStringLiteral("val"), *value != 0); }
  return row;
}

QJsonObject torrentConfigSection(const core::Document& document, bool details) {
  QJsonObject section{{QStringLiteral("id"), QStringLiteral("torrents")},
      {QStringLiteral("parent-id"), QStringLiteral("files")},
      {QStringLiteral("name"), configLabel(QT_TRANSLATE_NOOP("LocalRpcConfiguration", "Torrents"))}};
  if (details) {
    QJsonArray parameters;
    for (const auto& field : torrentConfigParameters) { parameters.push_back(torrentConfigParameter(document, field)); }
    section.insert(QStringLiteral("parameters"), parameters);
  }
  return section;
}
} // namespace

rpc::DispatchResult LocalRpcService::configuration(const rpc::Call& call) const {
  const auto rawParameters = call.arguments.value(QStringLiteral("parameters"));
  const auto rawSections = call.arguments.value(QStringLiteral("sections"));
  const auto parameters = optionalFieldList(rawParameters), sections = optionalFieldList(rawSections);
  if (!parameters || !sections) { return failure(QStringLiteral("Supply lists of configuration parameters or sections.")); }
  const auto source = storage::ConfigFile::load(lease_, "biglybt.config", storage::ApplicationSettingsLimits);
  if (!source || source->recoverySource() != storage::RecoverySource::Primary) {
    return failure(QStringLiteral("The original configuration is unavailable."));
  }
  const auto& document = source->document();
  QJsonObject result;
  if (!rawParameters.isUndefined() && !rawParameters.isNull()) {
    QJsonObject rows;
    for (const auto& field : torrentConfigParameters) {
      const auto key = QString::fromLatin1(field.key);
      if (!parameters->contains(key)) { continue; }
      auto row = torrentConfigParameter(document, field);
      row.insert(QStringLiteral("tree"), QJsonArray{QStringLiteral("torrents")});
      rows.insert(key, row);
    }
    result.insert(QStringLiteral("parameters"), rows);
  }
  if ((!rawSections.isUndefined() && !rawSections.isNull()) || rawParameters.isUndefined() || rawParameters.isNull()) {
    const auto userMode = originalInteger(document, "User Mode", 0).value_or(0);
    auto maxMode = call.arguments.value(QStringLiteral("max-user-mode"));
    if (call.jsonrpc2 && maxMode.isUndefined()) { maxMode = call.arguments.value(QStringLiteral("max_user_mode")); }
    const auto qualifiedMode = maxMode.isUndefined() ? userMode : maxMode.toInt(-2);
    if (qualifiedMode < -1) { return failure(QStringLiteral("Invalid configuration user mode.")); }
    QJsonObject rows;
    const auto files = [&] {
      return QJsonObject{{QStringLiteral("id"), QStringLiteral("files")},
          {QStringLiteral("parent-id"), QStringLiteral("root")},
          {QStringLiteral("name"), configLabel(QT_TRANSLATE_NOOP("LocalRpcConfiguration", "Files"))}};
    };
    const auto requested = sections->isEmpty() ? QSet<QString>{QStringLiteral("root")} : *sections;
    for (const auto& id : requested) {
      QJsonObject row;
      if (qualifiedMode >= 0) {
        if (id == u"torrents") { row = torrentConfigSection(document, true); }
        else if (id == u"files") { row = files(); row.insert(QStringLiteral("sub-sections"), QJsonArray{torrentConfigSection(document, false)}); }
        else if (id == u"root") { row.insert(QStringLiteral("sub-sections"), QJsonArray{files()}); }
      }
      rows.insert(id, row);
    }
    result.insert(QStringLiteral("user-mode"), userMode);
    result.insert(QStringLiteral("sections"), rows);
  }
  return result;
}

rpc::DispatchResult LocalRpcService::writeConfiguration(const rpc::Call& call) const {
  const auto access = lease_.sourceAccess(true);
  auto source = access ? authorizedSettings() : std::nullopt;
  if (!source) { return permission(); }
  const auto value = call.arguments.value(QStringLiteral("parameters"));
  if (!value.isObject() || value.toObject().size() > 64) { return failure(QStringLiteral("Supply a map of configuration parameters.")); }
  auto section = call.arguments.value(QStringLiteral("section-id"));
  if (call.jsonrpc2 && section.isUndefined()) { section = call.arguments.value(QStringLiteral("section_id")); }
  if (!section.isUndefined() && section != QJsonValue(QStringLiteral("torrents"))) {
    return failure(QStringLiteral("The selected configuration section is unavailable."));
  }

  QJsonObject errors, success, sections;
  auto& document = source->document();
  const auto values = value.toObject();
  for (auto entry = values.begin(); entry != values.end(); ++entry) {
    const auto field = std::ranges::find_if(torrentConfigParameters, [&](const auto& item) {
      return entry.key() == QLatin1StringView(item.key);
    });
    if (field == torrentConfigParameters.end()) {
      errors.insert(entry.key(), QStringLiteral("Parameter is unavailable"));
      continue;
    }
    if (!entry.value().isBool() && !entry.value().isNull()) {
      errors.insert(entry.key(), QStringLiteral("Parameter value must be Boolean"));
      continue;
    }
    const bool prepared = entry.value().isNull() ? document.eraseValue(field->key).has_value() :
        document.replaceValue(field->key, entry.value().toBool() ? "i1e" : "i0e").has_value();
    if (!prepared) { return failure(QStringLiteral("The original torrent configuration could not be prepared.")); }
    auto row = torrentConfigParameter(document, *field);
    row.insert(QStringLiteral("section-id"), QStringLiteral("torrents"));
    success.insert(entry.key(), row);
  }
  if (!success.isEmpty()) { sections.insert(QStringLiteral("torrents"), torrentConfigSection(document, true)); }
  const QJsonObject response{{QStringLiteral("success"), success}, {QStringLiteral("error"), errors},
      {QStringLiteral("user-mode"), originalInteger(document, "User Mode", 0).value_or(0)}, {QStringLiteral("sections"), sections}};
  if (document.serialize() != document.originalBytes() && !source->save(lease_)) {
    return failure(QStringLiteral("The original torrent configuration could not be saved."));
  }
  return response;
}
