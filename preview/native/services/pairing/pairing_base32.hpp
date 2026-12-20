// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QStringView>
#include <optional>
#include <span>

namespace biglybtc::pairing::detail {
inline constexpr QByteArrayView Alphabet("ABCDEFGHIJKLMNOPQRSTUVWXYZ234567");

inline QByteArray base32(std::span<const unsigned char> bytes) {
  unsigned accumulator = 0, count = 0;
  QByteArray result;
  for (const auto byte : bytes) {
    accumulator = (accumulator << 8) | byte;
    count += 8;
    while (count >= 5) {
      count -= 5;
      result += Alphabet[(accumulator >> count) & 31U];
    }
  }
  if (count) { result += Alphabet[(accumulator << (5 - count)) & 31U]; }
  return result;
}

inline std::optional<QByteArray> parseBase32(QStringView text, qsizetype maximum) {
  if (text.empty() || text.size() > (maximum * 8 + 4) / 5) { return {}; }
  unsigned accumulator = 0, count = 0;
  QByteArray bytes;
  for (const auto character : text) {
    if (character.unicode() > 127) { return {}; }
    const auto found = Alphabet.indexOf(character.toLatin1());
    if (found < 0) { return {}; }
    accumulator = (accumulator << 5) | static_cast<unsigned>(found);
    count += 5;
    if (count >= 8) {
      count -= 8;
      bytes += static_cast<char>(accumulator >> count);
    }
  }
  if (bytes.isEmpty() || count >= 5 || (accumulator & ((1U << count) - 1U))) { return {}; }
  return bytes;
}

inline std::span<const unsigned char> octets(QByteArrayView bytes) {
  return {reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<std::size_t>(bytes.size())};
}

} // namespace biglybtc::pairing::detail
