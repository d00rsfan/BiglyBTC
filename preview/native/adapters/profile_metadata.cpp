// SPDX-License-Identifier: GPL-2.0-or-later
#include "profile.hpp"
#include "parsed_config_cache.hpp"
#include <new>

namespace biglybtc::storage {
struct ParsedConfigCache::StateRows {
  using Row = std::pair<std::string_view, const core::Node*>;
  core::Document source;
  const core::Node* stateList;
  std::vector<Row> byHash;
};

namespace {
// The cache entry owns the index. Readers may lose this hint to eviction
// or another decode. A worker must never pin an old library after a read.
thread_local std::weak_ptr<const ParsedConfigCache::StateRows> recentRows;
}

void ParsedConfigCache::prepareStateRows(Entry& entry) {
  if (entry.rows) {
    recentRows = entry.rows;
    return;
  }
  // Build only on a byte-equal cache hit. Keep the original linear path
  // for small lists and when the index would exceed the state budget.
  const auto& encoded = std::get<EncodedDocument>(entry.document);
  if (!encoded.compressed()) { return; }
  const auto& source = encoded.document();
  const auto* stateList = source.find("state");
  if (!stateList || stateList->type != core::Node::Type::List || stateList->children.size() < 64) { return; }
  constexpr auto overhead = sizeof(StateRows) + 64;
  constexpr std::size_t maximumIndexBytes = 2 * 1024 * 1024;
  const auto remaining = std::min(maximumIndexBytes, MaximumStateBytes - entry.bytes);
  if (remaining < overhead) { return; }
  const auto limit = (remaining - overhead) / sizeof(StateRows::Row);
  if (stateList->children.size() > limit) { return; }
  try {
    auto rows = std::make_shared<StateRows>(StateRows{source, stateList, {}});
    auto& sorted = rows->byHash;
    sorted.reserve(stateList->children.size());
    if (sorted.capacity() > limit) { return; }
    for (const auto& row : stateList->children) {
      const auto* hash = row.find("hash");
      if (hash && hash->type == core::Node::Type::Bytes) { sorted.emplace_back(hash->bytes, &row); }
    }
    std::ranges::sort(sorted, {}, &StateRows::Row::first);
    const auto bytes = overhead + sorted.capacity() * sizeof(StateRows::Row);
    entry.bytes += bytes;
    statistics.retainedBytes += bytes;
    entry.rows = std::move(rows);
    recentRows = entry.rows;
  } catch (const std::bad_alloc&) { /* Optional acceleration. */ }
}

std::expected<const core::Node*,Error> ParsedConfigCache::stateRow(
    const core::Node& stateList, std::string_view key) {
  const auto duplicate = [] {
    return std::unexpected(Error{ErrorCode::Conflict, "The original state cache has duplicate entries for this torrent"});
  };
  // The caller holds the freshly decoded document. The index shares its
  // immutable tree, so pointer equality identifies this exact list.
  if (const auto rows = recentRows.lock(); rows && rows->stateList == &stateList) {
    const auto matches = std::ranges::equal_range(rows->byHash, key, {}, &StateRows::Row::first);
    if (matches.size() > 1) { return duplicate(); }
    return matches.empty() ? nullptr : matches.front().second;
  }
  const core::Node* selected = nullptr;
  for (const auto& entry : stateList.children) {
    const auto* identity = entry.find("hash");
    if (identity && identity->type == core::Node::Type::Bytes && identity->bytes == key) {
      if (selected) { return duplicate(); }
      selected = &entry;
    }
  }
  return selected;
}

std::expected<EncodedDocument,CodecError> ProfileLease::decodeMetadataSnapshot(
    std::string_view key,std::string input,core::Limits limits) const {
  auto access=sourceAccess();if(!access){return std::unexpected(CodecError::Unavailable);}
  std::shared_ptr<ParsedConfigCache> cache;
  try{if(!ownership_->parsedConfigs){ownership_->parsedConfigs=std::make_shared<ParsedConfigCache>();}cache=ownership_->parsedConfigs;}catch(const std::bad_alloc&){/* Optional acceleration. */}
  if(cache){ParsedConfigCache::increment(cache->statistics.loads);
    if(auto found=cache->find<EncodedDocument>(key,limits,input)){return std::move(*found);}
    ParsedConfigCache::increment(cache->statistics.parses);
  }
  auto parsed=EncodedDocument::parse(std::move(input),limits);
  if(parsed&&cache){try{cache->remember(key,limits,*parsed);}catch(const std::bad_alloc&){/* Preserve actual decode result. */}}
  return parsed;
}

} // namespace biglybtc::storage
