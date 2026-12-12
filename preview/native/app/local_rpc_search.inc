// SPDX-License-Identifier: GPL-2.0-or-later
namespace {
constexpr auto RpcSearchTime = std::chrono::seconds(60);
constexpr qsizetype DefaultRpcSearchReplyBytes = 1024 * 1024;
constexpr std::size_t RpcRowsPerSearchEngine = 100;

QString newRpcSearchId() {
  std::array<quint32, 4> entropy;
  QRandomGenerator::system()->fillRange(entropy.data(), entropy.size());
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
  QString sid;
  sid.reserve(26);
  unsigned bits = 0, buffer = 0;
  for (const auto byte : std::as_bytes(std::span(entropy))) {
    buffer = (buffer << 8) | std::to_integer<unsigned>(byte);
    bits += 8;
    while (bits >= 5) {
      bits -= 5;
      sid += QLatin1Char(alphabet[(buffer >> bits) & 31]);
    }
  }
  sid += QLatin1Char(alphabet[(buffer << (5 - bits)) & 31]);
  return sid;
}

QJsonObject rpcSearchEngine(const search::MetasearchCatalogRow& row) {
  constexpr std::array selection{u"no", u"auto", u"manual", u"force_no"};
  constexpr std::array source{u"unknown", u"vuze", u"local", u"rss", u"unused"};
  constexpr std::array types{u"unknown", u"regexp", u"json", u"plugin"};
  const auto lookup = [](const auto& names, std::int32_t index) {
    return QStringView(names[static_cast<std::size_t>(index)]).toString();
  };
  const auto type = row.type.value_or(0);
  const auto icon = [&]() -> QJsonValue {
    if (row.iconUrl) { return text(*row.iconUrl); }
    const auto expanded = search::expandMetasearchQuery(row.recipe->configuredUrl, "query");
    if (!expanded) { return QJsonValue(QJsonValue::Null); }
    const auto parts = search::metasearchRequestParts(*expanded);
    if (!parts) { return QJsonValue(QJsonValue::Null); }
    const auto url = QUrl::fromEncoded(QByteArray(parts->url.data(), qsizetype(parts->url.size())), QUrl::StrictMode);
    if (!url.isValid() || url.host().isEmpty()) { return QJsonValue(QJsonValue::Null); }
    return url.adjusted(QUrl::RemoveUserInfo | QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment).toString() +
        QStringLiteral("/favicon.ico");
  };
  return {{QStringLiteral("id"), text(row.selected.uid)}, {QStringLiteral("name"), text(row.name)},
      {QStringLiteral("favicon"), icon()}, {QStringLiteral("dl_link_css"), QString{}},
      {QStringLiteral("selected"), lookup(selection, row.selectionState.value_or(0))},
      {QStringLiteral("source"), lookup(source, row.origin.value_or(0))},
      {QStringLiteral("type"), type >= 0 && type < static_cast<int>(types.size()) ? QJsonValue(lookup(types, type)) : QJsonValue(type)}};
}

QJsonObject rpcSearchResult(const search::MetasearchRowValues& value, qint64 now, const ui::TransferDisplaySettings& units) {
  QDateTime date;
  if (value.publicationText) {
    const auto input = text(*value.publicationText).trimmed();
    date = QDateTime::fromString(input, Qt::ISODate);
    if (!date.isValid()) { date = QDateTime::fromString(input, Qt::RFC2822Date); }
  }
  const auto stamp = date.isValid() ? date.toMSecsSinceEpoch() : 0;
  const auto seeds = value.superSeeds > 0
      ? std::bit_cast<qint32>(10u * static_cast<quint32>(value.superSeeds) +
          static_cast<quint32>(QRandomGenerator::global()->bounded(10)) + static_cast<quint32>(std::max(value.seeds, 0)))
      : value.seeds > 0 ? value.seeds : -1;
  auto rank = QString::number(value.rank.value_or(-1.0f), 'g', 8);
  if (!rank.contains(u'.') && !rank.contains(u'e') && std::isfinite(value.rank.value_or(-1.0f))) { rank += QStringLiteral(".0"); }
  QJsonObject row{{QStringLiteral("tf"), QString::number(now / 1000)},
      {QStringLiteral("ts"), QString::number(stamp)},
      {QStringLiteral("d"), date.isValid() ? localRpcResultAge(now - stamp) : QStringLiteral("unknown")},
      {QStringLiteral("n"), text(value.title.value_or(""))},
      {QStringLiteral("c"), text(value.category.value_or(""))},
      {QStringLiteral("ct"), text(value.contentType.value_or(""))},
      {QStringLiteral("s"), QString::number(seeds)},
      {QStringLiteral("p"), QString::number(value.peers)},
      {QStringLiteral("lb"), QString::number(static_cast<qint64>(std::max<std::int64_t>(0, value.size)))},
      {QStringLiteral("l"), value.size < 0 ? QStringLiteral("-1") : localRpcResultSize(ui::transferBytes(value.size, units))},
      {QStringLiteral("r"), rank},
      {QStringLiteral("pr"), value.privateTorrent ? QStringLiteral("1") : QStringLiteral("0")}};
  const auto addText = [&](QString key, const std::optional<std::string>& item) {
    if (item && !item->empty()) { row.insert(std::move(key), text(*item)); }
  };
  const auto addNumber = [&](QString key, int number) {
    if (number >= 0) { row.insert(std::move(key), QString::number(number)); }
  };
  addText(QStringLiteral("cdp"), value.detailsLink);
  addText(QStringLiteral("dl"), value.torrentLink);
  addText(QStringLiteral("dbl"), value.downloadButtonLink);
  addText(QStringLiteral("pl"), value.playLink);
  addText(QStringLiteral("h"), value.hash);
  addText(QStringLiteral("u"), value.uid);
  addText(QStringLiteral("dk"), value.drmKey);
  addNumber(QStringLiteral("gr"), value.completed);
  addNumber(QStringLiteral("co"), value.comments);
  addNumber(QStringLiteral("v"), value.votes);
  addNumber(QStringLiteral("vd"), value.votesDown);
  if (!value.categoryTags.empty()) {
    QJsonArray tags;
    for (const auto& tag : value.categoryTags) { tags.push_back(text(tag)); }
    row.insert(QStringLiteral("tgs"), tags);
  }
  return row;
}
} // namespace

std::expected<QJsonObject, storage::Error> SessionBridge::searchLocalRpc(const plugins::rpc::Call& call) {
  using Code = storage::ErrorCode;
  const auto error = [](Code code, const char* message) { return std::unexpected(storage::Error{code, message}); };
  if (!host_ || !host_->rssFetchAllowed()) { return error(Code::Unsupported, "Saved search is unavailable in this profile mode"); }
  auto& host = *host_;
  pollRpcMetasearch();
  const auto limit = call.resultByteBudget.value_or(DefaultRpcSearchReplyBytes);
  const auto now = std::chrono::steady_clock::now();
  if (call.method == u"vuze-search-start") {
    if (const auto ready = storage::requireNoPendingSubscriptionAcquisition(host.lease); !ready) {
      return std::unexpected(ready.error());
    }
    if (guardedLibraryRecovery(host.lease)) { return error(Code::Conflict, "Profile recovery is required before searching"); }
    const auto term = call.arguments.value(QStringLiteral("expression"));
    if (!term.isString()) { return error(Code::InvalidFormat, "Search expression missing"); }
    const auto expression = term.toString();
    const auto bytes = expression.toUtf8();
    if (bytes.isEmpty() || bytes.size() > static_cast<qsizetype>(ui::MaximumMetasearchQueryBytes) ||
        bytes.contains('\0') || QString::fromUtf8(bytes) != expression) {
      return error(Code::InvalidFormat, "Search must be bounded UTF8 text");
    }
    if (host.rpcSearch || host.metasearchCommand || host.metasearchProviderActive() || host.rssFetch ||
        host.subscriptionAcquisition || (host.subscriptions && host.subscriptions->active())) {
      return error(Code::Busy, "Another saved-source operation is active");
    }
    try {
      auto& service = ensureMetasearch();
      const auto catalog = service.catalog(host.lease, host.columnLayoutSession);
      if (!catalog) { return error(Code::Conflict, "Saved search engines could not be read"); }
      auto job = std::make_shared<Host::RpcSearch>();
      job->sid = newRpcSearchId();
      job->deadline = now + RpcSearchTime;
      QJsonArray engines;
      std::vector<search::SavedMetasearchSelector> selected;
      for (const auto& row : *catalog) {
        if (row.issue || !row.recipe) { continue; }
        if (selected.size() == ui::MaximumMetasearchQueryEngines) {
          return error(Code::Unsupported, "Too many saved search engines are enabled");
        }
        if (text(row.selected.uid).toUtf8().toStdString() != row.selected.uid) {
          return error(Code::InvalidFormat, "A saved search engine ID is invalid");
        }
        selected.push_back(row.selected);
        job->engines.push_back({text(row.selected.uid), {}, {}, false});
        engines.append(rpcSearchEngine(row));
      }
      if (selected.empty()) { return error(Code::Missing, "No search templates available"); }
      QJsonObject response{{QStringLiteral("sid"), job->sid}, {QStringLiteral("engines"), engines}};
      if (QJsonDocument(response).toJson(QJsonDocument::Compact).size() > limit) {
        return error(Code::Unsupported, "Saved engine list exceeds the RPC reply limit");
      }
      plugins::rpc::ReplyCommit startReply;
      if (call.replyCommit) {
        auto pending = std::make_shared<char>();
        job->pendingStart = pending;
        job->started = false;
        startReply = [weak = std::weak_ptr(job), pending = std::move(pending)]() mutable noexcept {
          if (const auto active = weak.lock()) { active->started = true; }
          pending.reset();
        };
      }
      const auto started = service.beginSearch(host.lease, host.columnLayoutSession, std::move(selected), bytes.toStdString());
      if (!started) { return std::unexpected(storage::Error{Code::Conflict, metasearchFailure(started.error()).toStdString()}); }
      job->nonce = *started;
      host.rpcSearch = std::move(job);
      if (call.replyCommit) { *call.replyCommit = std::move(startReply); }
      return response;
    } catch (const Failure& cause) { return std::unexpected(cause.error); }
  }

  const auto sid = call.arguments.value(QStringLiteral("sid"));
  if (!sid.isString()) { return error(Code::InvalidFormat, "SID missing"); }
  const auto job = host.rpcSearch;
  if (!job || job->sid != sid.toString()) { return error(Code::Missing, "SID not found - already complete?"); }
  if (call.method == u"vuze-search-cancel") {
    host.closeRpcSearch();
    return QJsonObject{{QStringLiteral("sid"), sid}, {QStringLiteral("complete"), true}};
  }
  if (!job->pendingReply.expired()) { return error(Code::Busy, "A search results reply is still being written"); }

  const auto engineStatus = [](const auto& engine) {
    QJsonObject row{{QStringLiteral("id"), engine.uid}, {QStringLiteral("complete"), false}};
    if (!engine.error.isEmpty()) { row.insert(QStringLiteral("error"), engine.error); }
    return row;
  };
  QJsonArray statuses;
  for (const auto& engine : job->engines) { statuses.push_back(engineStatus(engine)); }
  const QJsonObject base{{QStringLiteral("sid"), sid}, {QStringLiteral("engines"), statuses}, {QStringLiteral("complete"), false}};
  qsizetype budget = limit - QJsonDocument(base).toJson(QJsonDocument::Compact).size();
  QJsonArray engines;
  std::vector<std::size_t> counts;
  bool complete = job->complete;
  for (const auto& engine : job->engines) {
    auto row = engineStatus(engine);
    if (!engine.rows.empty()) { budget -= QByteArrayView(",\"results\":[]").size(); }
    QJsonArray results;
    for (const auto& result : engine.rows) {
      const auto size = QJsonDocument(result).toJson(QJsonDocument::Compact).size() + 1;
      if (budget < size) { break; }
      budget -= size;
      results.push_back(result);
    }
    const auto count = static_cast<std::size_t>(results.size());
    counts.push_back(count);
    const bool engineComplete = engine.complete && count == engine.rows.size();
    row.insert(QStringLiteral("complete"), engineComplete);
    if (count) { row.insert(QStringLiteral("results"), results); }
    complete = complete && engineComplete;
    engines.push_back(std::move(row));
  }
  QJsonObject response{{QStringLiteral("sid"), sid}, {QStringLiteral("engines"), engines}, {QStringLiteral("complete"), complete}};
  const bool noPage = job->complete && !complete && std::ranges::all_of(counts, [](auto count) { return count == 0; });
  if (noPage || QJsonDocument(response).toJson(QJsonDocument::Compact).size() > limit) {
    return error(Code::Unsupported, "Search results exceed the RPC reply limit");
  }
  auto pending = std::make_shared<char>();
  job->pendingReply = pending;
  auto delivered = [weak = std::weak_ptr(job), counts = std::move(counts), complete, pending = std::move(pending)]() mutable noexcept {
    if (const auto active = weak.lock()) {
      for (std::size_t index = 0; index < counts.size(); ++index) {
        auto& rows = active->engines[index].rows;
        for (std::size_t acknowledged = 0; acknowledged < counts[index]; ++acknowledged) { rows.pop_front(); }
      }
      active->delivered = complete;
    }
    pending.reset();
  };
  if (call.replyCommit) { *call.replyCommit = std::move(delivered); }
  else { delivered(); }
  return response;
}

void SessionBridge::pollRpcMetasearch() {
  if (!host_ || !host_->rpcSearch) { return; }
  auto& host = *host_;
  auto& job = *host.rpcSearch;
  const auto now = std::chrono::steady_clock::now();
  if (job.delivered || (job.complete && now >= job.deadline)) { host.closeRpcSearch(); return; }
  if (!job.started) {
    if (job.pendingStart.expired() || now >= job.deadline) { host.closeRpcSearch(); }
    return;
  }
  if (job.complete) { return; }
  const auto finish = [&](QString error) {
    if (host.metasearch) { host.metasearch->discardSearch(); }
    for (auto& engine : job.engines) {
      if (!engine.complete) { engine.complete = true; engine.error = error; }
    }
    job.complete = true;
    job.deadline = now + RpcSearchTime;
  };
  if (now >= job.deadline) { finish(QStringLiteral("Timeout")); return; }
  if (!host.rssFetchAllowed() || !host.metasearch || guardedLibraryRecovery(host.lease) ||
      !storage::requireNoPendingSubscriptionAcquisition(host.lease)) { finish(QStringLiteral("Search cancelled")); return; }
  const auto update = host.metasearch->poll(host.lease, host.columnLayoutSession);
  if (!update) { finish(metasearchFailure(update.error())); return; }
  if (!*update) { return; }
  const auto& outcome = **update;
  if (outcome.queryNonce != job.nonce || outcome.cancelled) { finish(QStringLiteral("Search cancelled")); return; }
  const auto engine = std::ranges::find(job.engines, text(outcome.engine.engine.uid), &Host::RpcSearch::Engine::uid);
  if (engine == job.engines.end() || engine->complete) { finish(QStringLiteral("Search engine identity changed")); return; }
  const auto resultTime = wallMillis();
  std::set<std::string_view> hashes;
  std::vector<const search::MetasearchRowValues*> rows;
  rows.reserve(outcome.engine.rows.size());
  for (const auto& result : outcome.engine.rows) {
    const auto& value = result.values;
    if (!value.title || text(*value.title).trimmed().isEmpty()) { continue; }
    if (value.hash && !value.hash->empty() && !hashes.insert(*value.hash).second) { continue; }
    rows.push_back(&value);
  }
  if (rows.size() > RpcRowsPerSearchEngine) {
    const auto rank = [](const auto* row) { return row->rank.value_or(-1.0f); };
    std::stable_sort(rows.begin(), rows.end(), [&](const auto* left, const auto* right) {
      if (std::isnan(rank(left)) || std::isnan(rank(right))) { return std::isnan(rank(left)) && !std::isnan(rank(right)); }
      return rank(left) > rank(right);
    });
    rows.resize(RpcRowsPerSearchEngine);
  }
  const auto units = host.lastSnapshot ? host.lastSnapshot->units : ui::TransferDisplaySettings{};
  for (const auto* value : rows) { engine->rows.push_back(rpcSearchResult(*value, resultTime, units)); }
  engine->complete = true;
  if (outcome.engine.failure) {
    engine->error = outcome.engine.diagnostic.empty() ? metasearchFailure(*outcome.engine.failure) : text(outcome.engine.diagnostic).left(512);
  }
  if (outcome.done) { finish(QStringLiteral("Search engine did not complete")); }
}
