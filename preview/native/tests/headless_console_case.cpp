// SPDX-License-Identifier: GPL-2.0-or-later
#include "headless_console.hpp"
#include "session_bridge.hpp"

#include <QCoreApplication>
#include <iostream>
#include <sstream>
#include <unistd.h>

using namespace biglybtc;

int main(int argc, char** argv) {
  QCoreApplication application(argc, argv);
  int input[2];
  if (pipe(input) || dup2(input[0], STDIN_FILENO) < 0) { return 1; }
  if (input[0] != STDIN_FILENO) { close(input[0]); }
  app::SessionBridge bridge;
  app::HeadlessConsole console(bridge, [] { return true; });
  console.start();
  auto library = std::make_shared<ui::LibraryPresentation>();
  library->revision = 5;
  auto& row = library->items.emplace_back();
  row.hash = QStringLiteral("A");
  row.name = QStringLiteral("example");
  row.state = QStringLiteral("Seeding");
  row.activeDownload = true;
  bridge.snapshotReady(library);
  const auto listing = [&](const std::string& command, const std::string& expected) {
    if (write(input[1], command.data(), command.size()) != static_cast<ssize_t>(command.size())) { return false; }
    std::ostringstream output;
    auto* original = std::cout.rdbuf(output.rdbuf());
    QCoreApplication::processEvents();
    std::cout.rdbuf(original);
    return output.str() == expected;
  };
  const auto shown = [&](bool expected) {
    return listing("sh t x\n", expected ? "1  example  Seeding\nTotal Connected Peers (seeds/peers): 0 / 0\n" : "No torrents.\n");
  };
  if (!shown(false)) { return 2; }
  bridge.progressReady({{row.hash, 5}, 0, 0, 128, row.state});
  if (!shown(true)) { return 3; }
  bridge.progressReady({{row.hash, 4}, 0, 0, 0, row.state});
  if (!shown(true)) { return 4; }
  bridge.progressReady({{row.hash, 5}, 0, 0, 0, row.state});
  if (!shown(false)) { return 5; }
  bridge.progressReady({{row.hash, 5}, 0, 64, 0, row.state});
  if (!shown(true)) { return 6; }
  bridge.snapshotReady(library);
  if (!shown(false)) { return 7; }
  row.swarmConnections = std::array{2, 3};
  bridge.snapshotReady(library);
  if (!listing("sh t 1 1\n", "1  example  Seeding\n2  example  Seeding\nTotal Connected Peers (seeds/peers): 2 / 3\n")) { return 10; }
  bridge.progressReady({{row.hash, 5}, 0, 0, 128, row.state, std::array{1, 4}});
  bridge.progressReady({{row.hash, 4}, 0, 0, 128, row.state});
  if (!listing("sh t x\n", "1  example  Seeding\nTotal Connected Peers (seeds/peers): 1 / 4\n")) { return 11; }
  row.localError = QString{};
  bridge.snapshotReady(library);
  bridge.progressReady({{row.hash, 5}, 123, 10, 0, QStringLiteral("Checking 74.5%")});
  bridge.progressReady({{row.hash, 5}, -1, 0, 0, QStringLiteral("Invalid")});
  bridge.progressReady({{row.hash, 4}, 456, 0, 0, QStringLiteral("Stale")});
  constexpr char details[] = "sh t x\nshow 1\nshow typo\nsh +1\n";
  if (write(input[1], details, sizeof(details) - 1) != sizeof(details) - 1) { return 8; }
  std::ostringstream output;
  auto* original = std::cout.rdbuf(output.rdbuf());
  QCoreApplication::processEvents();
  std::cout.rdbuf(original);
  if (output.str() != "1  example  Checking 74.5%\nTotal Connected Peers (seeds/peers): 0 / 0\nInfo on Torrent #1 (example)\n"
      "State: Checking 74.5%\nHash: A\nCompleted (bytes): 123\n"
      "Unknown command. Enter help for commands.\nUnknown command. Enter help for commands.\n") { return 9; }
  close(input[1]);
  return 0;
}
