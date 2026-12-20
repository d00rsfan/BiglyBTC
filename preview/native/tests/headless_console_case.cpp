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
  const auto shown = [&](bool expected) {
    constexpr char command[] = "sh t x\n";
    if (write(input[1], command, sizeof(command) - 1) != sizeof(command) - 1) { return false; }
    std::ostringstream output;
    auto* original = std::cout.rdbuf(output.rdbuf());
    QCoreApplication::processEvents();
    std::cout.rdbuf(original);
    return output.str() == (expected ? "1  example  Seeding\n" : "No torrents.\n");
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
  close(input[1]);
  return 0;
}
