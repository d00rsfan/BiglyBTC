// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QString>
#include <optional>

namespace biglybtc::ui { class LibraryWindow; }

namespace biglybtc::app {
class SessionBridge;
struct LocalMediaInterface {
  QString name;
  QString address;
};

struct LocalMediaProgram {
  QString executable;
  QByteArray sha256;
};
using LocalMediaFfmpeg = LocalMediaProgram;

#if defined(__linux__)
inline constexpr bool mediaAnalysisSupported = true;
#else
inline constexpr bool mediaAnalysisSupported = false;
#endif

void bindLocalMediaControls(ui::LibraryWindow&, SessionBridge&, std::optional<LocalMediaInterface> = {},
    std::optional<LocalMediaFfmpeg> = {}, std::optional<LocalMediaProgram> mediaInfo = {});
} // namespace biglybtc::app
