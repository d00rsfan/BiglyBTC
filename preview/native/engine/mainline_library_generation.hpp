// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "biglybtc/bencode.hpp"

#include <optional>
#include <set>

namespace biglybtc::engine::detail {

struct MainlineLibraryGeneration {
  std::optional<std::int64_t> creationTime, addedTime;
  bool operator==(const MainlineLibraryGeneration&) const = default;
};

inline bool uniqueMainlineDictionary(const core::Node& dictionary) {
  if (dictionary.type != core::Node::Type::Dictionary || dictionary.children.size() % 2) { return false; }
  std::set<std::string_view> keys;
  for (std::size_t i = 0; i < dictionary.children.size(); i += 2) {
    const auto& key = dictionary.children[i];
    if (key.type != core::Node::Type::Bytes || !keys.insert(key.bytes).second) { return false; }
  }
  return true;
}

inline std::optional<MainlineLibraryGeneration> readMainlineLibraryGeneration(const core::Node& row,
    const core::Node* attributes) {
  if (!uniqueMainlineDictionary(row) || (attributes && !uniqueMainlineDictionary(*attributes))) { return {}; }
  const auto* parameters = attributes ? attributes->find("parameters") : nullptr;
  if (parameters && !uniqueMainlineDictionary(*parameters)) { return {}; }
  const auto* created = row.find("creationTime");
  const auto* added = parameters ? parameters->find("stats.download.added.time") : nullptr;
  MainlineLibraryGeneration result;
  if (created) {
    if (created->type != core::Node::Type::Integer || created->integer < 0) { return {}; }
    result.creationTime = created->integer;
  }
  if (added) {
    if (added->type != core::Node::Type::Integer || added->integer < 0) { return {}; }
    result.addedTime = added->integer;
  }
  return result;
}

} // namespace biglybtc::engine::detail
