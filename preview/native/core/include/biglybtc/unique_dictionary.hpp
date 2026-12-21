// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "biglybtc/bencode.hpp"
#include <set>

namespace biglybtc::core {

// Bencoded dictionaries normally have strictly increasing byte keys.
// Accept older unsorted dictionaries too, checking the entire sequence
// for duplicates, including keys seen before the first inversion.
inline bool hasUniqueDictionaryKeys(const Node& node) {
  const auto& children = node.children;
  if (node.type != Node::Type::Dictionary || children.size() % 2 != 0) {
    return false;
  }
  for (std::size_t i = 0; i < children.size(); i += 2) {
    if (children[i].type != Node::Type::Bytes) { return false; }
    if (i == 0 || children[i - 2].bytes < children[i].bytes) { continue; }
    if (children[i - 2].bytes == children[i].bytes) { return false; }
    std::set<std::string_view> keys;
    for (std::size_t j = 0; j < children.size(); j += 2) {
      if (children[j].type != Node::Type::Bytes || !keys.insert(children[j].bytes).second) {
        return false;
      }
    }
    break;
  }
  return true;
}

} // namespace biglybtc::core
