// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "biglybtc/bencode.hpp"
#include <optional>
namespace biglybtc::storage::detail {
// Default original BDecoder keys are Java ISO-8859-1 strings. Requested UTF-8
// host names must match that representation without repairing saved key bytes.
std::optional<std::string> originalKeyBytes(std::string_view utf8);
const core::Node* findOriginalKey(const core::Node& dictionary, std::string_view utf8);
}
