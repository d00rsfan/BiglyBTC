// SPDX-License-Identifier: GPL-2.0-or-later
#include "lan_tracker_message.hpp"
#include <QByteArray>
#include <array>
#include <fstream>
#include <iostream>

int main(int argc, char** argv) {
  using namespace biglybtc::lan;
  if (argc != 2) { return 1; }
  std::ifstream reference(argv[1]);
  const Instance origin{"generated-instance", "BiglyBT_fixture",
      QHostAddress(QStringLiteral("10.3.0.2")), QHostAddress(QStringLiteral("192.0.2.21")), 43210, 43211, 43212};
  const auto lookup = QByteArray::fromHex("ef473bbc24024ac1d66b318ac96bb31a95fd9a7d").toStdString();
  const std::array messages{
      Message{MessageKind::Alive, origin, false, 0, {}},
      Message{MessageKind::Bye, origin, false, 0, {}},
      Message{MessageKind::Search, origin, false, 4, {}},
      Message{MessageKind::Track, origin, false, 5, lookup, false},
      Message{MessageKind::SearchReply, origin, false, 4, "requester"},
      Message{MessageKind::TrackReply, origin, false, 5, "requester", true},
      Message{MessageKind::Alive, origin, false, 0, {}},
      Message{MessageKind::Alive, origin, true, 0, {}},
  };
  std::string name, route, hex, first;
  for (const auto& message : messages) {
    if (!(reference >> name >> route >> hex)) { return 1; }
    const auto wire = QByteArray::fromHex(QByteArray::fromStdString(hex)).toStdString();
    if (first.empty()) { first = wire; }
    if (decodeMessage(wire) != message || encodeMessage(message) != wire) {
      std::cerr << "LAN wire differs for " << name << ' ' << route << '\n';
      return 1;
    }
  }
  if (reference >> name) { return 1; }

  const auto corrupt = [&](std::string_view from, std::string_view to) {
    auto wire = first;
    wire.replace(wire.find(from), from.size(), to);
    return wire;
  };
  const auto legacy = decodeMessage(corrupt("3:dp2i43212e", ""));
  if (!legacy || legacy->origin.nonDataUdp != origin.udp ||
      decodeMessage(corrupt("3:veri1e", "3:veri2e")) ||
      decodeMessage(corrupt("3:veri1e", "3:veri1e3:veri1e")) ||
      decodeMessage(corrupt("2:tpi43210e", "2:tpi65536e")) ||
      decodeMessage(corrupt("8:10.3.0.2", "9:localhost")) ||
      decodeMessage(first.substr(0, first.size() - 1)) || decodeMessage(first + std::string(4096, 'x'))) {
    std::cerr << "LAN validation accepted malformed input or lost the original UDP fallback\n";
    return 1;
  }
  std::cout << "8 Java LAN datagrams round-tripped, with legacy and malformed cases\n";
}
